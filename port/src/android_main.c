/* FE4 Enhanced Edition - Android SDL2 bootstrap, 0.5 alpha.
 * Uses the LakeSnes core from FE4 PC Port. Includes a fixed screenshot preview.
 * The original project's MIT notices must be retained.
 */
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "snes.h"
#include "sha1.h"
#include "padmap.h"
#include "fe4wide.h"
#include "cheats.h"

#define ROM_SHA1 "2b6eb74646a527ba293b0e004db3e0134a28dc6c"
#define ROM_BYTES (8 * 1024 * 1024)
#define RATE 48000
#define FPS 60.0988
static uint32_t wideBuf[FE4WIDE_W * 239];
static int16_t samples[8192 * 2];
static char savepath[1024];
/* Original frontend display presets. Not imported third-party shaders.
 * Effects are applied only to the video output, never to game state.
 */
enum { DISPLAY_ORIGINAL, DISPLAY_CRT_LIGHT, DISPLAY_CRT_CLASSIC,
       DISPLAY_CRT_PRO, DISPLAY_CRT_ADVANCED, DISPLAY_SMOOTH, DISPLAY_COUNT };
static int display_setting=DISPLAY_ORIGINAL;
static const char *const display_names[DISPLAY_COUNT]={
    "ORIGINAL PIXEL","CRT LIGHT","CRT CLASSIC","CRT PROFESSIONAL","CRT ADVANCED","HD SMOOTH"
};
#define DISPLAY_H 224
#define DISPLAY_W FE4WIDE_W
#include "fe4_preview.inc"
static uint32_t display_smooth[DISPLAY_W*2*DISPLAY_H*2];
static uint32_t display_glow[DISPLAY_W*DISPLAY_H];

typedef struct {
    SDL_Texture *mask, *smooth;
    int preset, w, h, mask_ok, failed;
} DisplayEffects;

/* Edge-aware 2x enlargement. Preserve flat colors; soften stair-step edges
 * using only existing neighbor colors, with no invented detail. */
static void display_scale2x(const uint32_t *src, uint32_t *dst, int w, int h) {
    for(int y=0;y<h;y++) for(int x=0;x<w;x++) {
        uint32_t e=src[y*w+x], b=src[(y?y-1:y)*w+x], d=src[y*w+(x?x-1:x)],
          f=src[y*w+(x+1<w?x+1:x)], z=src[(y+1<h?y+1:y)*w+x];
        uint32_t a=e,c=e,g=e,i=e;
        if(b!=z && d!=f) {if(d==b)a=d;if(b==f)c=f;if(d==z)g=d;if(z==f)i=f;}
        size_t j=(size_t)y*2*w*2+x*2;
        dst[j]=a;dst[j+1]=c;dst[j+w*2]=g;dst[j+w*2+1]=i;
    }
}
/* Restrained luminous bleed for the advanced preset. A tiny, separable
 * neighborhood approximation is not a full phosphor simulation. */
static uint32_t display_glow_pixel(uint32_t p, uint32_t b,uint32_t d,uint32_t f,uint32_t z) {
    unsigned out=0xff000000u;
    for(int shift=0;shift<=16;shift+=8) {
        unsigned v=(p>>shift)&255u, max=(b>>shift)&255u;
        unsigned n=(d>>shift)&255u;if(n>max)max=n;
        n=(f>>shift)&255u;if(n>max)max=n;
        n=(z>>shift)&255u;if(n>max)max=n;
        if(max>v && max>140) v+=(max-v)/16;
        if(v>255)v=255;
        out|=v<<shift;
    }
    return out;
}
static void display_advanced_pixels(const uint32_t *src,uint32_t *dst,int w,int h) {
    for(int y=0;y<h;y++) for(int x=0;x<w;x++) {
        int k=y*w+x;
        dst[k]=display_glow_pixel(src[k],src[(y?y-1:y)*w+x],src[y*w+(x?x-1:x)],
                     src[y*w+(x+1<w?x+1:x)],src[(y+1<h?y+1:y)*w+x]);
    }
}
/* A multiplicative mask is generated at the actual output size, not at
 * 400x224. Scanlines follow native rows even at non-integer scaling.
 * Fade the raster on smaller displays to reduce aliasing. */
static uint32_t display_mask_pixel(int preset,int x,int y,int w,int h) {
    (void)w;
    int phase=(int)(((int64_t)(2*y+1)*DISPLAY_H*128/h)&255);
    int edge=phase<128?128-phase:phase-128;
    int strength=preset==DISPLAY_CRT_LIGHT?32:preset==DISPLAY_CRT_CLASSIC?66:preset==DISPLAY_CRT_PRO?49:78;
    if(h<DISPLAY_H*2) strength=strength*h/(DISPLAY_H*2);
    int gain=255-(strength*edge*edge)/(128*128), r=gain,g=gain,b=gain;
    if(preset!=DISPLAY_CRT_LIGHT && h>=DISPLAY_H*2) {
        int mask=preset==DISPLAY_CRT_PRO?19:preset==DISPLAY_CRT_CLASSIC?15:29;
        int triad=x%3;
        if(preset==DISPLAY_CRT_CLASSIC) triad=(x+((y/3)&1))%3;
        if(preset==DISPLAY_CRT_ADVANCED) {
            triad=(x+((y/4)&1))%3;
            if((y%4)==3) {r=r*247/255;g=g*247/255;b=b*247/255;}
        }
        if(triad!=0)r=r*(255-mask)/255;
        if(triad!=1)g=g*(255-mask)/255;
        if(triad!=2)b=b*(255-mask)/255;
    }
    return 0xff000000u|((uint32_t)r<<16)|((uint32_t)g<<8)|(uint32_t)b;
}
static void display_release(DisplayEffects *fx) {
    if(fx->mask)SDL_DestroyTexture(fx->mask);
    if(fx->smooth)SDL_DestroyTexture(fx->smooth);
    memset(fx,0,sizeof(*fx));fx->preset=-1;
}
static int display_mask_prepare(SDL_Renderer *renderer,DisplayEffects *fx,int preset) {
    int rw=0,rh=0;
    if(SDL_GetRendererOutputSize(renderer,&rw,&rh)!=0||rw<=0||rh<=0)return 0;
    int w=rw,h=rh;
    if((int64_t)rw*DISPLAY_H>(int64_t)rh*DISPLAY_W)w=(int)((int64_t)rh*DISPLAY_W/DISPLAY_H);
    else h=(int)((int64_t)rw*DISPLAY_H/DISPLAY_W);
    if(w<1||h<1||w>4096||h>4096||(int64_t)w*h>8500000)return 0;
    if(fx->preset==preset && fx->w==w && fx->h==h)return fx->mask_ok;
    if(fx->mask){SDL_DestroyTexture(fx->mask);fx->mask=NULL;}
    fx->preset=preset;fx->w=w;fx->h=h;fx->mask_ok=0;
    uint32_t *pixels=malloc((size_t)w*h*sizeof(*pixels));
    if(!pixels)return 0;
    for(int y=0;y<h;y++)for(int x=0;x<w;x++)pixels[(size_t)y*w+x]=display_mask_pixel(preset,x,y,w,h);
    SDL_Texture *t=SDL_CreateTexture(renderer,SDL_PIXELFORMAT_ARGB8888,SDL_TEXTUREACCESS_STATIC,w,h);
    if(t && SDL_SetTextureBlendMode(t,SDL_BLENDMODE_MOD)==0 &&
       SDL_SetTextureScaleMode(t,SDL_ScaleModeNearest)==0 &&
       SDL_UpdateTexture(t,NULL,pixels,w*4)==0) {fx->mask=t;fx->mask_ok=1;}
    else if(t)SDL_DestroyTexture(t);
    free(pixels);
    return fx->mask_ok;
}
/* Render the entire existing widescreen frame. App overlay is drawn later,
 * so pause text is not affected by the CRT raster. On unsupported graphics
 * paths, return to the original pixel renderer instead of going black. */
static int display_draw(SDL_Renderer *renderer,SDL_Texture *base,DisplayEffects *fx,const SDL_Rect *dst) {
    const uint32_t *source=dst?preview_pixels:wideBuf;
    const int p=display_setting;
    SDL_Texture *selected=base;
    const uint32_t *pixels=source;
    int crt=p>=DISPLAY_CRT_LIGHT && p<=DISPLAY_CRT_ADVANCED;
    int ok=1;
    if(p==DISPLAY_SMOOTH) {
        if(!fx->smooth) {
            fx->smooth=SDL_CreateTexture(renderer,SDL_PIXELFORMAT_ARGB8888,SDL_TEXTUREACCESS_STREAMING,DISPLAY_W*2,DISPLAY_H*2);
            if(fx->smooth && (SDL_SetTextureBlendMode(fx->smooth,SDL_BLENDMODE_NONE)!=0 ||
                 SDL_SetTextureScaleMode(fx->smooth,SDL_ScaleModeNearest)!=0)) {
                SDL_DestroyTexture(fx->smooth);fx->smooth=NULL;
            }
        }
        if(fx->smooth) {
            display_scale2x(source,display_smooth,DISPLAY_W,DISPLAY_H);
            if(SDL_UpdateTexture(fx->smooth,NULL,display_smooth,DISPLAY_W*2*4)==0)selected=fx->smooth;
            else ok=0;
        } else ok=0;
    }
    if(crt && !display_mask_prepare(renderer,fx,p))ok=0;
    if(selected==base) {
        if(ok && p==DISPLAY_CRT_ADVANCED) {
            display_advanced_pixels(source,display_glow,DISPLAY_W,DISPLAY_H);pixels=display_glow;
        }
        int scale=ok && (p==DISPLAY_CRT_CLASSIC||p==DISPLAY_CRT_ADVANCED)?SDL_ScaleModeLinear:SDL_ScaleModeNearest;
        if(SDL_SetTextureScaleMode(base,scale)!=0)ok=0;
        if(SDL_UpdateTexture(base,NULL,pixels,DISPLAY_W*4)!=0)ok=0;
    }
    SDL_SetRenderDrawColor(renderer,0,0,0,255);
    if(dst) SDL_SetRenderDrawColor(renderer,10,25,49,255);
    SDL_RenderClear(renderer);
    if(ok && SDL_RenderCopy(renderer,selected,NULL,dst)!=0)ok=0;
    if(ok && crt && SDL_RenderCopy(renderer,fx->mask,NULL,dst)!=0)ok=0;
    if(!ok) {
        SDL_SetTextureScaleMode(base,SDL_ScaleModeNearest);
        SDL_UpdateTexture(base,NULL,source,DISPLAY_W*4);
        SDL_RenderClear(renderer);SDL_RenderCopy(renderer,base,NULL,dst);
    }
    return ok;
}


static void save_battery(Snes *s) {
    uint8_t data[8192];
    if (!s || snes_saveBattery(s, NULL) != sizeof(data)) return;
    snes_saveBattery(s, data);
    char tmp[1040];
    snprintf(tmp, sizeof(tmp), "%s.tmp", savepath);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    size_t n = fwrite(data, 1, sizeof(data), f);
    int status = fclose(f);
    if (n == sizeof(data) && status == 0) {
        if (rename(tmp, savepath) != 0) remove(tmp);
    } else remove(tmp);
}
static void load_battery(Snes *s) {
    uint8_t data[8192];
    FILE *f = fopen(savepath, "rb");
    if (!f) return;
    if (fread(data, 1, sizeof(data), f) == sizeof(data) && fgetc(f) == EOF)
        snes_loadBattery(s, data, sizeof(data));
    fclose(f);
}
/* Mobile pause menu and local state files. No assets or ROM data included. */
#define QSTATE_MAX (2 * 1024 * 1024)
#define QSTATE_HEADER 88
#define MANUAL_SLOTS 3
#define RECOVERY_SLOT 4
#define CASUAL_SLOT 5
#define SLOT_COUNT 6
static const uint8_t state_magic[8] = {'F','E','4','Q','S','0','0','1'};
static int speed_setting = 2, auto_setting = 0, assist_setting = 0, slot_setting = 1;
static char configpath[1200];
/* Optional host-side rules for the supported, user-provided ROM.
 * Do not modify the ROM or permanent stats. No game data is distributed.
 * Normal + Classic uses the unmodified combat path.
 */
enum { DIFF_EASY, DIFF_NORMAL, DIFF_HARD, DIFF_LUNATIC, DIFF_COUNT };
static int difficulty_setting = DIFF_NORMAL, casual_setting = 0;
static const char *const difficulty_names[] = {"EASY", "NORMAL", "HARD", "LUNATIC"};
static unsigned withdrawn_count, mode_clock;
typedef struct { int handle, slot, object, stage, chapter; unsigned deadline; } Withdrawal;
static Withdrawal withdrawal;

static int mode_word(const uint8_t *r, int p) { return r[p] | (r[p+1]<<8); }
static void mode_put(uint8_t *r, int p, int v) { uint16_t u=(uint16_t)v; r[p]=(uint8_t)u; r[p+1]=(uint8_t)(u>>8); }
static int mode_clamp(int v, int lo, int hi) { return v<lo?lo:v>hi?hi:v; }
static int mode_ptr(const uint8_t *r, int p) {
    int b=r[p+2]; if(b!=0x7e && b!=0x7f) return -1;
    int o=((b-0x7e)<<16)|mode_word(r,p);
    return o>=0x2000 && o+0x40<=0x20000 ? o : -1;
}
static int mode_member(const uint8_t *r, int h) {
    int list=0x2180+mode_word(r,0x2180);
    if(list<0x2180 || list+5>0x2400) return 0;
    int n=r[list+4]; if(n>64 || list+5+2*n>0x2400) return 0;
    for(int i=0;i<n;i++) if(mode_word(r,list+5+2*i)==h) return 1;
    return 0;
}
static int mode_person_slot(Snes *s, int h) {
    uint8_t *r=s->ram;
    if(h<0x2000 || h>0xffe0 || r[h]>2) return -1;
    int bank=r[h+9], a=mode_word(r,h+7);
    if(bank==0x7e || bank==0x7f) {
        int p=mode_ptr(r,h+7); return p<0?-1:r[p+4]&0x7f;
    }
    int p=-1;
    if(bank>=0xc0) p=((bank-0xc0)<<16)|a;
    else if(bank>=0x80 && a>=0x8000) p=((bank-0x80)<<16)|a;
    else if(bank>=0x40 && bank<0x7e) p=0x400000|((bank-0x40)<<16)|a;
    if(!s->cart || !s->cart->rom || p<0 || (uint32_t)(p+5)>(uint32_t)s->cart->romSize) return -1;
    return s->cart->rom[p+4]&0x7f;
}
static int mode_map_slot(const uint8_t *r, int p) {
    int slot=mode_word(r,p), h=mode_word(r,p+6);
    if(slot<0 || slot>=0x90 || (slot&1) || h<0x2000 || h>0xffe0) return -1;
    if(mode_word(r,0x46eb+slot)!=h || !(mode_word(r,0x489b+slot)&0x80)) return -1;
    return slot;
}
static int mode_player_side(Snes *s) {
    uint8_t *r=s->ram;
    /* Exclude event scenes, arena/non-map combats, and unrelated NPC fights. */
    if(mode_word(r,0x171a)!=0 || r[0x4ea9]!=0 || r[0x0d6a]>11) return 0;
    int a=mode_map_slot(r,0x4eb5), b=mode_map_slot(r,0x4f15);
    if(a<0 || b<0 || a==b) return 0;
    int team_a=mode_word(r,0x477b+a), team_b=mode_word(r,0x477b+b);
    if(team_a==0 && team_b>0 && team_b<8 && mode_member(r,mode_word(r,0x4eb5+6))) return 0x4eb5;
    if(team_b==0 && team_a>0 && team_a<8 && mode_member(r,mode_word(r,0x4f15+6))) return 0x4f15;
    return 0;
}
static void mode_difficulty(Snes *s) {
    if(difficulty_setting==DIFF_NORMAL) return;
    int player=mode_player_side(s); if(!player) return;
    int enemy=player==0x4eb5?0x4f15:0x4eb5;
    static const int adjust[DIFF_COUNT][4]={{-4,-3,-10,-5},{0,0,0,0},{3,2,10,5},{6,4,20,10}};
    uint8_t *r=s->ram;
    const int *d=adjust[difficulty_setting];
    int atk=mode_word(r,enemy+0x3a), def=mode_word(r,enemy+0x3c);
    int hit=(int16_t)mode_word(r,enemy+0x34), avoid=(int16_t)mode_word(r,enemy+0x36);
    /* Preserve the cannot-attack sentinel, leave invalid/special fields alone. */
    if(atk>255 || def>254 || hit < -255 || hit > 255 || avoid < -255 || avoid > 255) return;
    if(atk!=255) mode_put(r,enemy+0x3a,mode_clamp(atk+d[0],0,254));
    mode_put(r,enemy+0x3c,mode_clamp(def+d[1],0,254));
    mode_put(r,enemy+0x34,mode_clamp(hit+d[2],-255,255));
    mode_put(r,enemy+0x36,mode_clamp(avoid+d[3],-255,255));
    for(int i=0;i<2;i++) {
        int u=i?enemy:player, v=i?player:enemy;
        mode_put(r,u+0x32,mode_clamp((int16_t)mode_word(r,u+0x34)-(int16_t)mode_word(r,v+0x36),0,100));
    }
}
/* Experimental retreat: keep the standard on-map removal, suppress the
 * permanent "gone" mark and death event ONLY for a verified ordinary combat
 * defeat of a named non-leader player unit. Restore 1 HP after removal.
 * No changes to story losses, leader game-over, arena or enemy losses.
 */
static void mode_hook(Cpu *c) {
    /* The interpreter invokes hooks before checking interrupts. Do not apply
     * modifiers to an instruction that is about to be interrupted/retried. */
    if(c->resetWanted || c->intWanted || c->waiting || c->stopped) return;
    if(c->k!=0x84 && c->k!=0x81) return;
    Snes *s=c->mem; uint8_t *r=s->ram;
    if(c->k==0x84 && (c->pc==0xd68f || c->pc==0xb7e3)) {
        if(withdrawal.stage==1) withdrawal=(Withdrawal){0};
        mode_difficulty(s);
    }
    if(!casual_setting) return;
    if(withdrawal.stage && (r[0x0d6a]!=withdrawal.chapter || (int32_t)(mode_clock-withdrawal.deadline)>0)) {
        /* Expiry before mutation is safe; after mutation keep the transition
         * blocked for saves and let the player restore the backup. */
        if(withdrawal.stage==1) withdrawal=(Withdrawal){0};
        else withdrawal.stage=4;
    }
    if(c->k==0x84 && c->pc==0xe71d && !withdrawal.stage) {
        int p=mode_player_side(s); if(!p) return;
        int h=mode_word(r,0x056f), slot=mode_word(r,p);
        if(h!=mode_word(r,p+6) || !mode_member(r,h) || r[h]>2) return;
        int personal=mode_person_slot(s,h), o=mode_ptr(r,h+1);
        if(personal<=1 || o<0 || (mode_word(r,o)&0x0200)) return;
        int hp=r[o+0x0d], damage=mode_word(r,0x0574);
        if(hp<=0 || damage<hp || damage>255) return;
        withdrawal=(Withdrawal){h,slot,o,1,r[0x0d6a],mode_clock+3600};
    }
    if(withdrawal.stage==1 && c->k==0x84 && c->pc==0xe721 &&
       r[withdrawal.object+0x0d]!=0) withdrawal=(Withdrawal){0};
    if(withdrawal.stage==1 && c->k==0x81 && c->pc==0xb0da) withdrawal=(Withdrawal){0};
    if(withdrawal.stage==1 && c->k==0x84 && c->pc==0xa9ab) {
        int h=withdrawal.handle, o=withdrawal.object;
        if(!c->mf && c->a==0x0200 && mode_word(r,0x056f)==h &&
           mode_word(r,0x0d85)==withdrawal.slot && mode_ptr(r,h+1)==o &&
           mode_word(r,0x171a)==0 && r[o+0x0d]==0 && mode_member(r,h)) {
            c->a=0; withdrawal.stage=2;
        }
    }
    if(withdrawal.stage==2 && c->k==0x84 && c->pc==0xb981) {
        if(mode_word(r,0x056f)==withdrawal.handle && mode_word(r,0x0d85)==withdrawal.slot &&
           mode_word(r,0x171a)==0 && !(mode_word(r,withdrawal.object)&0x0200)) {
            c->pc=0xb997; withdrawal.stage=3;
        } else withdrawal.stage=4;
    }
    if(withdrawal.stage==3 && c->k==0x81 && c->pc==0xb0c2) {
        int h=withdrawal.handle, o=withdrawal.object, slot=withdrawal.slot;
        if(mode_word(r,0x0d85)==slot && mode_word(r,0x46eb+slot)==h &&
           !(mode_word(r,0x489b+slot)&0x80) && mode_ptr(r,h+1)==o &&
           mode_member(r,h) && !(mode_word(r,o)&0x0200) && r[o+0x0d]==0) {
            r[o+0x0d]=1; withdrawn_count++; withdrawal=(Withdrawal){0};
        } else withdrawal.stage=4;
    }
}
static void mode_update_hook(void) {
    cpu_execHook=(difficulty_setting!=DIFF_NORMAL || casual_setting || withdrawal.stage)?mode_hook:NULL;
}


static int write_atomic(const char *path, const void *data, size_t len) {
    char tmp[1240];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) return 0;
    FILE *f = fopen(tmp, "wb");
    if (!f) return 0;
    int ok = fwrite(data, 1, len, f) == len && fflush(f) == 0;
    if (fclose(f) != 0) ok = 0;
    if (ok && rename(tmp, path) == 0) return 1;
    remove(tmp);
    return 0;
}
static int state_path(const char *dir, int slot, char path[1200]) {
    if (slot < 0 || slot >= SLOT_COUNT) return 0;
    int n = slot == 0 ? snprintf(path, 1200, "%s/fe4-naga.qs-auto", dir)
          : slot == RECOVERY_SLOT ? snprintf(path, 1200, "%s/fe4-naga.qs-recovery", dir)
          : slot == CASUAL_SLOT ? snprintf(path, 1200, "%s/fe4-naga.qs-before-casual", dir)
          : snprintf(path, 1200, "%s/fe4-naga.qs%d", dir, slot);
    return n >= 0 && n < 1200;
}
static int slot_exists(const char *dir, int slot) {
    char path[1200];
    if (!state_path(dir, slot, path)) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}
static int state_io(Snes *s, const char *dir, int slot, int saving) {
    char path[1200], hash[41];
    if (!state_path(dir, slot, path) || (saving && withdrawal.stage)) return 0;
    int len = snes_saveState(s, NULL);
    if (len <= 0 || len > QSTATE_MAX) return 0;
    size_t total = (size_t)len + QSTATE_HEADER;
    uint8_t *d = malloc(total);
    if (!d) return 0;
    int ok = 0;
    if (saving) {
        memcpy(d, state_magic, 8);
        memcpy(d + 8, ROM_SHA1, 40);
        if (snes_saveState(s, d + QSTATE_HEADER) == len) {
            sha1(d + QSTATE_HEADER, len, hash);
            memcpy(d + 48, hash, 40);
            ok = write_atomic(path, d, total);
        }
    } else {
        FILE *f = fopen(path, "rb");
        if (f) {
            ok = fread(d, 1, total, f) == total && fgetc(f) == EOF && !ferror(f);
            fclose(f);
        }
        if (ok) {
            sha1(d + QSTATE_HEADER, len, hash);
            ok = !memcmp(d, state_magic, 8) && !memcmp(d + 8, ROM_SHA1, 40)
                && !memcmp(d + 48, hash, 40);
        }
        /* Quick states must not silently rewind the separate in-game save. */
        if (ok) {
            uint8_t battery[8192];
            ok = snes_saveBattery(s, NULL) == (int)sizeof(battery);
            if (ok) {
                snes_saveBattery(s, battery);
                ok = snes_loadState(s, d + QSTATE_HEADER, len);
                snes_loadBattery(s, battery, sizeof(battery));
                if (ok) { withdrawal=(Withdrawal){0}; mode_update_hook(); s->ppu->skipRender = false; s->apu->dsp->sampleCount = 0; }
            }
        }
    }
    free(d);
    return ok;
}
static void load_config(void) {
    FILE *f = fopen(configpath, "r");
    if (!f) return;
    char version[16];
    int speed, autosave, assist, slot, diff=DIFF_NORMAL, casual=0, display=DISPLAY_ORIGINAL;
    int count=fscanf(f,"%15s %d %d %d %d %d %d %d",version,&speed,&autosave,&assist,&slot,&diff,&casual,&display);
    fclose(f);
    if(count<5 || (strcmp(version,"FE4QOL1") && strcmp(version,"FE4QOL2") && strcmp(version,"FE4QOL3"))) return;
    if(speed>=2 && speed<=4) speed_setting=speed;
    auto_setting=autosave==1; assist_setting=assist==1;
    if(slot>=0 && slot<SLOT_COUNT) slot_setting=slot;
    difficulty_setting=DIFF_NORMAL; casual_setting=0; display_setting=DISPLAY_ORIGINAL;
    if((!strcmp(version,"FE4QOL2") || !strcmp(version,"FE4QOL3")) && count>=7) {
        if(diff>=0 && diff<DIFF_COUNT) difficulty_setting=diff;
        casual_setting=casual==1;
    }
    if(!strcmp(version,"FE4QOL3") && count==8 && display>=0 && display<DISPLAY_COUNT)display_setting=display;
}
static int save_config(void) {
    char d[96];
    int n=snprintf(d,sizeof(d),"FE4QOL3 %d %d %d %d %d %d %d\n",speed_setting,auto_setting,assist_setting,slot_setting,difficulty_setting,casual_setting,display_setting);
    return n>0 && n<(int)sizeof(d) && write_atomic(configpath,d,(size_t)n);
}
static int casual_backup(Snes *s, const char *dir) {
    char p[1200];
    if(snprintf(p,sizeof(p),"%s/fe4-naga.srm.before-casual",dir)>=(int)sizeof(p)) return 0;
    FILE *f=fopen(p,"rb");
    if(f) { int ok=fseek(f,0,SEEK_END)==0 && ftell(f)==8192; fclose(f); return ok; }
    uint8_t data[8192];
    if(snes_saveBattery(s,NULL)!=(int)sizeof(data)) return 0;
    snes_saveBattery(s,data);
    return write_atomic(p,data,sizeof(data));
}
/* Restrict built-in assists and automatic checkpoints to the player's map. */
static int player_map(Snes *s) {
    Ppu *p = s->ppu;
    const BgLayer *b = &p->bgLayer[0];
    return p->mode == 1 && b->tilemapAdr == 0x5000 && b->tileAdr == 0
        && !b->tilemapWider && !b->tilemapHigher && p->layer[0].mainScreenEnabled
        && (s->ram[0xD7] | (s->ram[0xD8] << 8)) != 0xC144 && s->ram[0xD91] == 0;
}
static int apply_assist(Snes *s, int what) {
    if (!assist_setting || !player_map(s) || !s->cart || !s->cart->rom) return 0;
    return cheat_apply(s->ram, s->cart->rom, (int)s->cart->romSize, what, 1);
}

/* Tiny original 5x7 font for the app overlay (no original game artwork). */
typedef struct { char c; uint8_t r[7]; } Glyph;
static const Glyph glyphs[] = {
 {'A',{14,17,17,31,17,17,17}}, {'B',{30,17,17,30,17,17,30}},
 {'C',{14,17,16,16,16,17,14}}, {'D',{30,17,17,17,17,17,30}},
 {'E',{31,16,16,30,16,16,31}}, {'F',{31,16,16,30,16,16,16}},
 {'G',{14,17,16,23,17,17,15}}, {'H',{17,17,17,31,17,17,17}},
 {'I',{14,4,4,4,4,4,14}}, {'J',{7,2,2,2,18,18,12}},
 {'K',{17,18,20,24,20,18,17}}, {'L',{16,16,16,16,16,16,31}},
 {'M',{17,27,21,21,17,17,17}}, {'N',{17,25,21,19,17,17,17}},
 {'O',{14,17,17,17,17,17,14}}, {'P',{30,17,17,30,16,16,16}},
 {'Q',{14,17,17,17,21,18,13}}, {'R',{30,17,17,30,20,18,17}},
 {'S',{15,16,16,14,1,1,30}}, {'T',{31,4,4,4,4,4,4}},
 {'U',{17,17,17,17,17,17,14}}, {'V',{17,17,17,17,17,10,4}},
 {'W',{17,17,17,21,21,27,17}}, {'X',{17,17,10,4,10,17,17}},
 {'Y',{17,17,10,4,4,4,4}}, {'Z',{31,1,2,4,8,16,31}},
 {'0',{14,17,19,21,25,17,14}}, {'1',{4,12,4,4,4,4,14}},
 {'2',{14,17,1,2,4,8,31}}, {'3',{30,1,1,14,1,1,30}},
 {'4',{2,6,10,18,31,2,2}}, {'5',{31,16,16,30,1,1,30}},
 {'6',{14,16,16,30,17,17,14}}, {'7',{31,1,2,4,8,8,8}},
 {'8',{14,17,17,14,17,17,14}}, {'9',{14,17,17,15,1,1,14}},
 {'-',{0,0,0,31,0,0,0}}, {':',{0,4,4,0,4,4,0}},
 {'.',{0,0,0,0,0,4,4}}, {'/',{1,2,2,4,8,8,16}},
 {'?',{14,17,1,2,4,0,4}}, {'+',{0,4,4,31,4,4,0}}
};
static void fill(SDL_Renderer *r, int x, int y, int w, int h, Uint8 red, Uint8 green, Uint8 blue, Uint8 alpha) {
    SDL_Rect b = {x,y,w,h}; SDL_SetRenderDrawColor(r, red, green, blue, alpha); SDL_RenderFillRect(r, &b);
}
static void text5(SDL_Renderer *r, int x, int y, int scale, const char *str, Uint8 red, Uint8 green, Uint8 blue) {
    SDL_SetRenderDrawColor(r, red, green, blue, 255);
    for (; *str; str++, x += 6 * scale) {
        char c = *str; if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        for (size_t i = 0; i < sizeof(glyphs)/sizeof(glyphs[0]); i++) {
            if (glyphs[i].c != c) continue;
            for (int row = 0; row < 7; row++) for (int col = 0; col < 5; col++) if (glyphs[i].r[row] & (16 >> col)) {
                SDL_Rect p = {x + col * scale, y + row * scale, scale, scale};
                SDL_RenderFillRect(r, &p);
            }
            break;
        }
    }
}
enum { M_RESUME, M_SLOT, M_SAVE, M_LOAD, M_SPEED, M_AUTO, M_DISPLAY, M_DIFFICULTY, M_DEATH, M_ASSIST,
       M_HEAL, M_GOLD, M_EXP, M_COUNT };
enum { ACT_NONE, ACT_UP, ACT_DOWN, ACT_LEFT, ACT_RIGHT, ACT_OK, ACT_BACK, ACT_MENU };
typedef struct {
    int open, selected, confirm, block_buttons, display_menu, preview, startup;
    Uint32 flash;
    char notice[64];
    Uint32 until;
} Overlay;
static void notify(Overlay *m, const char *str) {
    snprintf(m->notice, sizeof(m->notice), "%s", str);
    m->until = SDL_GetTicks() + 2800;
}
static int menu_action(const SDL_Event *e, SDL_GameController *pad) {
    if (e->type == SDL_KEYDOWN) {
        switch (e->key.keysym.sym) {
        case SDLK_F1: case SDLK_ESCAPE: return e->key.repeat ? ACT_NONE : ACT_MENU;
        case SDLK_UP: return ACT_UP; case SDLK_DOWN: return ACT_DOWN;
        case SDLK_LEFT: return ACT_LEFT; case SDLK_RIGHT: return ACT_RIGHT;
        case SDLK_RETURN: case SDLK_x: return e->key.repeat ? ACT_NONE : ACT_OK;
        case SDLK_z: case SDLK_BACKSPACE: return e->key.repeat ? ACT_NONE : ACT_BACK;
        default: return ACT_NONE;
        }
    }
    if (e->type != SDL_CONTROLLERBUTTONDOWN || !pad ||
        e->cbutton.which != SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad))) return ACT_NONE;
    switch (e->cbutton.button) {
    case SDL_CONTROLLER_BUTTON_RIGHTSTICK: return ACT_MENU;
    case SDL_CONTROLLER_BUTTON_DPAD_UP: return ACT_UP;
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return ACT_DOWN;
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return ACT_LEFT;
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return ACT_RIGHT;
    case SDL_CONTROLLER_BUTTON_B: return ACT_OK; /* right face button: SNES A */
    case SDL_CONTROLLER_BUTTON_A: return ACT_BACK; /* bottom face button: SNES B */
    default: return ACT_NONE;
    }
}
static void set_menu(Overlay *m, int open, SDL_AudioDeviceID audio) {
    m->open = open; m->confirm = 0; m->display_menu=0;
    if (open) m->selected = M_RESUME; else m->block_buttons = 1;
    if (audio) { SDL_ClearQueuedAudio(audio); SDL_PauseAudioDevice(audio, open); }
}
static void option_adjust(Overlay *m, int delta, Snes *s) {
    switch (m->selected) {
    case M_SLOT: slot_setting = (slot_setting + delta + SLOT_COUNT) % SLOT_COUNT; break;
    case M_SPEED: speed_setting = 2 + (speed_setting - 2 + delta + 3) % 3; break;
    case M_AUTO: auto_setting = !auto_setting; break;
    case M_DISPLAY: m->display_menu=1; m->preview=display_setting; m->flash=0; return;
    case M_DIFFICULTY:
        if(withdrawal.stage) { notify(m,"WAIT OR LOAD RECOVERY"); return; }
        difficulty_setting=(difficulty_setting+delta+DIFF_COUNT)%DIFF_COUNT;
        mode_update_hook(); notify(m,"APPLIES TO NEXT BATTLE"); break;
    case M_DEATH:
        if(withdrawal.stage) { notify(m,"WAIT OR LOAD RECOVERY"); return; }
        if(!m->startup && (!player_map(s) || mode_word(s->ram,0x171a)!=0)) { notify(m,"CHANGE ON PLAYER MAP"); return; }
        if(!casual_setting) {
            /* Explicit confirmation with state and SRAM recovery. */
            m->confirm=M_DEATH+1; return;
        }
        casual_setting=0; mode_update_hook(); break;
    case M_ASSIST: assist_setting = !assist_setting; break;
    default: return;
    }
    if (!save_config()) notify(m, "CONFIG SAVE FAILED");
}
static int handle_menu(Overlay *m, int a, Snes *s, const char *dir, SDL_AudioDeviceID audio) {
    if (!m->open) { if (a == ACT_MENU) set_menu(m, 1, audio); return 0; }
    if (!a) return 0;
    if (m->display_menu) {
        if(a==ACT_BACK || a==ACT_MENU) {m->display_menu=0; return 0;}
        if(a==ACT_UP || a==ACT_LEFT) m->preview=(m->preview+DISPLAY_COUNT-1)%DISPLAY_COUNT;
        if(a==ACT_DOWN || a==ACT_RIGHT) m->preview=(m->preview+1)%DISPLAY_COUNT;
        if(a==ACT_OK) {display_setting=m->preview; m->flash=SDL_GetTicks()+350; if(!save_config()) notify(m,"CONFIG SAVE FAILED");}
        return 0;
    }
    if (m->confirm) {
        if (a == ACT_MENU || a == ACT_BACK) { m->confirm = 0; return 0; }
        if (a != ACT_OK) return 0;
        int row = m->confirm - 1; m->confirm = 0;
        if (row == M_DEATH) {
            if ((!m->startup && !player_map(s)) || withdrawal.stage || !casual_backup(s,dir) || (!m->startup && !state_io(s,dir,CASUAL_SLOT,1))) {
                notify(m,"CASUAL BACKUP FAILED"); return 0;
            }
            casual_setting=1; mode_update_hook();
            notify(m,save_config() ? "CASUAL BETA - BACKUP SAVED" : "CONFIG SAVE FAILED");
        } else if (row == M_SAVE) {
            notify(m, state_io(s, dir, slot_setting, 1) ? "STATE SAVED" : "SAVE FAILED");
        } else if (row == M_LOAD) {
            if (state_io(s, dir, slot_setting, 0)) {
                m->startup=0; set_menu(m, 0, audio); notify(m, "STATE LOADED"); return 1;
            }
            notify(m, "STATE MISSING OR INVALID");
        } else if (row >= M_HEAL && row <= M_EXP) {
            if (!assist_setting || !player_map(s)) { notify(m, "ASSISTS / PLAYER MAP ONLY"); return 0; }
            /* A spare recovery checkpoint is made before modifying game RAM. */
            if (!state_io(s, dir, RECOVERY_SLOT, 1)) { notify(m, "ASSIST BACKUP FAILED"); return 0; }
            int count = apply_assist(s, row == M_HEAL ? CHEAT_HEAL : row == M_GOLD ? CHEAT_GOLD : CHEAT_EXP);
            notify(m, count ? "ASSIST APPLIED - RECOVERY SAVED" : "NO VALID PLAYER UNITS");
        }
        return 0;
    }
    if (a == ACT_MENU || a == ACT_BACK) { if(withdrawal.stage==4) notify(m,"LOAD A SAFE STATE"); else {m->startup=0; set_menu(m, 0, audio);} return 0; }
    if (a == ACT_UP) { m->selected = (m->selected + M_COUNT - 1) % M_COUNT; return 0; }
    if (a == ACT_DOWN) { m->selected = (m->selected + 1) % M_COUNT; return 0; }
    if (a == ACT_LEFT || a == ACT_RIGHT) { option_adjust(m, a == ACT_LEFT ? -1 : 1,s); return 0; }
    if (a != ACT_OK) return 0;
    if (m->selected == M_RESUME) { if(withdrawal.stage==4) notify(m,"LOAD A SAFE STATE"); else {m->startup=0; set_menu(m, 0, audio);} }
    else if (m->selected == M_SLOT || m->selected == M_SPEED || m->selected == M_AUTO || m->selected == M_DISPLAY || m->selected == M_ASSIST || m->selected==M_DIFFICULTY || m->selected==M_DEATH) option_adjust(m, 1,s);
    else if (m->selected == M_SAVE) {
        if(m->startup) {notify(m,"BEGIN GAME FIRST"); return 0;}
        if (slot_setting == 0 || slot_setting >= RECOVERY_SLOT) notify(m, "SELECT MANUAL SLOT");
        else if (slot_exists(dir, slot_setting)) m->confirm = M_SAVE + 1;
        else notify(m, state_io(s, dir, slot_setting, 1) ? "STATE SAVED" : "SAVE FAILED");
    } else if (m->selected == M_LOAD) {
        if (slot_exists(dir, slot_setting)) m->confirm = M_LOAD + 1;
        else notify(m, "SLOT EMPTY");
    } else if (!assist_setting || !player_map(s)) notify(m, "ASSISTS / PLAYER MAP ONLY");
    else m->confirm = m->selected + 1;
    return 0;
}
static void draw_overlay(SDL_Renderer *r, Overlay *m, Snes *s, const char *dir, int speeding) {
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    if (m->open && m->display_menu) {
        /* Full widescreen frame fitted into the right panel. */
        fill(r,169,49,226,1,206,173,104,255);
        fill(r,169,175,226,1,206,173,104,255);
        fill(r,169,50,1,125,206,173,104,255);
        fill(r,394,50,1,125,206,173,104,255);
        fill(r,0,0,164,224,10,25,49,255);
        fill(r,0,0,400,17,10,25,49,255);
        fill(r,0,207,400,17,10,25,49,255);
        text5(r,8,5,1,"DISPLAY SETTINGS",241,218,170);
        text5(r,250,5,1,"FILTER PREVIEW",241,218,170);
        for(int i=0;i<DISPLAY_COUNT;i++) {
            int y=28+i*26, active=i==display_setting, cursor=i==m->preview;
            if(cursor) fill(r,4,y-4,156,23,44,82,135,255);
            if(active) fill(r,4,y-4,2,23,225,190,110,255);
            if(cursor && active && (Sint32)(m->flash-SDL_GetTicks())>0) fill(r,4,y-4,156,23,105,89,49,255);
            text5(r,9,y,1,display_names[i],active?255:225,active?224:232,active?150:240);
            if(active) text5(r,9,y+9,1,"ACTIVE",241,218,170);
        }
        text5(r,8,212,1,"D-PAD: PREVIEW   A: APPLY   B: BACK",190,205,225);
    } else if (m->open) {
        fill(r, 0,0,400,224,0,0,0,150);
        fill(r, 38,8,324,208,14,23,35,250);
        fill(r, 38,8,324,2,206,173,104,255);
        text5(r, 50, 17, 2, m->startup?"SETUP":"PAUSED", 241,218,170);
        text5(r, 266, 20, 1, "FE4 ENHANCED", 153,173,195);
        char labels[M_COUNT][42] = {
            "RESUME GAME", "", "SAVE STATE", "LOAD STATE", "", "", "", "", "", "",
            "HEAL PLAYER ARMY", "GOLD 50000 / UNIT", "EXP 99 / UNIT"
        };
        if(m->startup) snprintf(labels[M_RESUME],sizeof labels[M_RESUME],"BEGIN / CONTINUE GAME");
        if (slot_setting == 0)
            snprintf(labels[M_SLOT], sizeof labels[M_SLOT], "SLOT: AUTO - %s", slot_exists(dir,0) ? "USED" : "EMPTY");
        else if (slot_setting == RECOVERY_SLOT)
            snprintf(labels[M_SLOT], sizeof labels[M_SLOT], "SLOT: RECOVERY - %s", slot_exists(dir,RECOVERY_SLOT) ? "USED" : "EMPTY");
        else if(slot_setting==CASUAL_SLOT)
            snprintf(labels[M_SLOT], sizeof labels[M_SLOT], "SLOT: CASUAL BACKUP - %s", slot_exists(dir,CASUAL_SLOT) ? "USED" : "EMPTY");
        else snprintf(labels[M_SLOT], sizeof labels[M_SLOT], "SLOT: %d - %s", slot_setting, slot_exists(dir,slot_setting) ? "USED" : "EMPTY");
        snprintf(labels[M_SPEED], sizeof labels[M_SPEED], "R2 FAST FORWARD: X%d", speed_setting);
        snprintf(labels[M_AUTO], sizeof labels[M_AUTO], "AUTO CHECKPOINT: %s", auto_setting ? "ON" : "OFF");
        snprintf(labels[M_DISPLAY], sizeof labels[M_DISPLAY], "DISPLAY: %s", display_names[display_setting]);
        snprintf(labels[M_DIFFICULTY], sizeof labels[M_DIFFICULTY], "DIFFICULTY: %s", difficulty_names[difficulty_setting]);
        snprintf(labels[M_DEATH], sizeof labels[M_DEATH], "DEATH: %s", casual_setting ? "CASUAL BETA" : "CLASSIC");
        snprintf(labels[M_ASSIST], sizeof labels[M_ASSIST], "ASSISTS: %s", assist_setting ? "ON" : "OFF");
        for (int row=0; row<M_COUNT; row++) {
            int y = 35+row*12, selected = row==m->selected;
            if (selected) fill(r,45,y-2,310,11,44,65,87,255);
            int disabled = (row>=M_HEAL && (!assist_setting || !player_map(s))) || (row==M_SAVE && (!slot_setting || slot_setting>=RECOVERY_SLOT));
            Uint8 v = disabled ? 110 : 232;
            text5(r, 53,y,1,labels[row],v,v,disabled?120:239);
            if (selected) fill(r,46,y-2,2,11,206,173,104,255);
        }
        text5(r, 50, 190, 1, "D-PAD: SELECT / CHANGE", 165,185,204);
        text5(r, 50, 201, 1, "A: CONFIRM    B: BACK    R3: MENU", 165,185,204);
        if (m->confirm) {
            fill(r, 57,72,286,73,15,24,38,255);
            fill(r, 57,72,286,2,206,173,104,255);
            int row=m->confirm-1;
            const char *q=row==M_DEATH?"ENABLE EXPERIMENTAL CASUAL?":row==M_SAVE?"OVERWRITE THIS SLOT?":row==M_LOAD?"LOAD SELECTED STATE?":"APPLY ASSIST TO ALL UNITS?";
            text5(r,68,84,1,q,245,224,175);
            if (row==M_DEATH) text5(r,68,99,1,"CASUAL BACKUP WILL BE SAVED",195,210,221);
            else if (row>=M_HEAL) text5(r,68,99,1,"RECOVERY SLOT WILL HOLD BACKUP",195,210,221);
            else if (row==M_LOAD) text5(r,68,99,1,"UNSAVED PROGRESS WILL BE LOST",195,210,221);
            text5(r,68,125,1,"A: YES    B: CANCEL",222,232,240);
        }
    }
    if (m->notice[0] && (Sint32)(m->until - SDL_GetTicks()) > 0) {
        int w=(int)strlen(m->notice)*6+14; if(w>390)w=390;
        fill(r, (400-w)/2, m->open?210:9, w, 13,8,14,24,235);
        text5(r,(400-w)/2+7,m->open?212:11,1,m->notice,244,223,170);
    } else if (speeding > 1 && !m->open) {
        char label[12]; snprintf(label,sizeof label,"X%d SPEED",speeding);
        fill(r, 341,6,53,12,8,14,24,220); text5(r,345,8,1,label,244,223,170);
    }
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
}

static SDL_GameController *open_pad(void) {
    for (int i = 0; i < SDL_NumJoysticks(); i++)
        if (SDL_IsGameController(i)) {
            SDL_GameController *g = SDL_GameControllerOpen(i);
            if (g) return g;
        }
    return NULL;
}
static uint16_t buttons(SDL_GameController *g) {
    const Uint8 *k = SDL_GetKeyboardState(NULL);
    const SDL_Scancode keys[12] = {
        SDL_SCANCODE_Z, SDL_SCANCODE_A, SDL_SCANCODE_RSHIFT, SDL_SCANCODE_RETURN,
        SDL_SCANCODE_UP, SDL_SCANCODE_DOWN, SDL_SCANCODE_LEFT, SDL_SCANCODE_RIGHT,
        SDL_SCANCODE_X, SDL_SCANCODE_S, SDL_SCANCODE_Q, SDL_SCANCODE_W
    };
    uint16_t mask = 0;
    for (int b = 0; b < 12; b++)
        if (k[keys[b]] || (g && pad_input_down(g, PAD_DEFAULTS[b]))) mask |= 1u << b;
    if (g) {
        int x = SDL_GameControllerGetAxis(g, SDL_CONTROLLER_AXIS_LEFTX);
        int y = SDL_GameControllerGetAxis(g, SDL_CONTROLLER_AXIS_LEFTY);
        if (y < -16000) mask |= 1u << 4;
        if (y > 16000) mask |= 1u << 5;
        if (x < -16000) mask |= 1u << 6;
        if (x > 16000) mask |= 1u << 7;
    }
    if ((mask & 0x30) == 0x30) mask &= ~0x30;
    if ((mask & 0xc0) == 0xc0) mask &= ~0xc0;
    return mask;
}
int main(int argc, char **argv) {
    (void)argc; (void)argv;
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0) {
        SDL_Log("SDL_Init: %s", SDL_GetError()); return 1;
    }
    int result = 1;
    const char *error = NULL;
    Snes *s = NULL;
    uint8_t *rom = NULL;
    SDL_Window *window = NULL;
    SDL_Renderer *renderer = NULL;
    SDL_Texture *texture = NULL;
    DisplayEffects display_fx={0};display_fx.preset=-1;
    int display_failed=0;
    SDL_GameController *pad = NULL;
    SDL_AudioDeviceID audio = 0;
    const char *dir = SDL_AndroidGetInternalStoragePath();
    char rompath[1024];
    if (!dir || snprintf(rompath, sizeof(rompath), "%s/fe4-naga.sfc", dir) >= (int)sizeof(rompath) ||
        snprintf(savepath, sizeof(savepath), "%s/fe4-naga.srm", dir) >= (int)sizeof(savepath) ||
        snprintf(configpath, sizeof(configpath), "%s/fe4-qol.cfg", dir) >= (int)sizeof(configpath)) {
        error = "Cannot locate app storage."; goto done;
    }
    load_config();
    FILE *f = fopen(rompath, "rb");
    if (!f) { error = "Copy your Project Naga ROM to app storage as fe4-naga.sfc (ADB in this alpha)."; goto done; }
    rom = malloc(ROM_BYTES);
    size_t n = rom ? fread(rom, 1, ROM_BYTES, f) : 0;
    int extra = fgetc(f); fclose(f);
    if (n != ROM_BYTES || extra != EOF) { error = "Expected the 8 MiB headerless Project Naga ROM."; goto done; }
    char hash[41]; sha1(rom, ROM_BYTES, hash);
    if (strcmp(hash, ROM_SHA1)) { error = "ROM SHA-1 does not match the supported Project Naga build."; goto done; }
    if (!fe4wide_patchRom(rom, ROM_BYTES)) { error = "Widescreen patch failed."; goto done; }
    s = snes_init();
    if (!s || !snes_loadRom(s, rom, ROM_BYTES)) { error = "ROM load failed."; goto done; }
    free(rom); rom = NULL;
    load_battery(s);
    if(casual_setting && !casual_backup(s,dir)) casual_setting=0;
    mode_update_hook();
    fe4wide_attach(s, wideBuf);
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");
    window = SDL_CreateWindow("FE4 Enhanced Edition - 0.6 preview", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, FE4WIDE_W, 224, SDL_WINDOW_FULLSCREEN_DESKTOP);
    if (!window) { error = SDL_GetError(); goto done; }
    renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);
    if (!renderer) renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
    if (!renderer) { error = SDL_GetError(); goto done; }
    SDL_RenderSetLogicalSize(renderer, FE4WIDE_W, 224);
    texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, FE4WIDE_W, 224);
    if (!texture) { error = SDL_GetError(); goto done; }
    SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_NONE);
    SDL_SetTextureScaleMode(texture, SDL_ScaleModeNearest);
    SDL_AudioSpec want = {0};
    want.freq = RATE; want.format = AUDIO_S16SYS; want.channels = 2; want.samples = 1024;
    audio = SDL_OpenAudioDevice(NULL, 0, &want, NULL, 0);
    if (audio) SDL_PauseAudioDevice(audio, 0);
    else SDL_Log("Audio unavailable: %s", SDL_GetError());
    pad = open_pad();
    int running = 1, paused = 0, frames = 0, speed = 1;
    int trigger_chord = 0;
    unsigned shown_withdrawals=0;
    Overlay menu = {0};
    menu.startup=1; snes_runFrame(s); set_menu(&menu,1,audio);
    double carry = 0.0, elapsed = 0.0, autosave_time = 0.0;
    Uint64 freq = SDL_GetPerformanceFrequency(), last = SDL_GetPerformanceCounter();
    while (running) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT || e.type == SDL_APP_TERMINATING) running = 0;
            if (e.type == SDL_APP_WILLENTERBACKGROUND || e.type == SDL_APP_DIDENTERBACKGROUND) {
                paused = 1; if(!withdrawal.stage) save_battery(s);
                if (audio) { SDL_ClearQueuedAudio(audio); SDL_PauseAudioDevice(audio, 1); }
            }
            if (e.type == SDL_APP_DIDENTERFOREGROUND) {
                paused = 0; elapsed = 0; carry = 0; last = SDL_GetPerformanceCounter();
                display_release(&display_fx);display_failed=0;
                if (audio && !menu.open) SDL_PauseAudioDevice(audio, 0);
            }
            if (e.type == SDL_CONTROLLERDEVICEREMOVED && pad && !SDL_GameControllerGetAttached(pad)) {
                SDL_GameControllerClose(pad); pad = NULL;
            }
            if (e.type == SDL_CONTROLLERDEVICEADDED && !pad) pad = open_pad();
            if (!paused) {
                int action = menu_action(&e, pad);
                if (handle_menu(&menu, action, s, dir, audio)) {
                    elapsed = 0; carry = 0; autosave_time = 0;
                    if (audio) SDL_ClearQueuedAudio(audio);
                }
            }
        }
        if (!running) break;
        Uint64 now = SDL_GetPerformanceCounter();
        double dt = (double)(now - last) / (double)freq; last = now;
        if (paused) { elapsed = 0; SDL_Delay(20); continue; }
        /* R3 or F1/Esc opens the menu, with L2+R2 as a handheld fallback. */
        int chord = pad && pad_input_down(pad, PAD_LT) && pad_input_down(pad, PAD_RT);
        if (chord && !trigger_chord && withdrawal.stage!=4) {if(menu.display_menu) menu.display_menu=0; else if(!menu.startup) set_menu(&menu, !menu.open, audio);}
        trigger_chord = chord;
        uint16_t input = buttons(pad);
        if (menu.block_buttons && !input && !chord && !(pad && pad_input_down(pad,PAD_RT))) menu.block_buttons = 0;
        if (menu.open) {
            elapsed = 0; carry = 0;
            int applied=display_setting; if(menu.display_menu) display_setting=menu.preview;
            SDL_Rect preview_rect={170,50,224,125};
            int drawn=display_draw(renderer,texture,&display_fx,menu.display_menu?&preview_rect:NULL); display_setting=applied;
            if(!drawn) { if(!display_failed)notify(&menu,"FILTER UNAVAILABLE - ORIGINAL");display_failed=1; } else display_failed=0;
            draw_overlay(renderer, &menu, s, dir, 1);
            SDL_RenderPresent(renderer); SDL_Delay(16); continue;
        }
        if (menu.block_buttons) input = 0;
        const Uint8 *keys = SDL_GetKeyboardState(NULL);
        int fast = !menu.block_buttons && ((pad && pad_input_down(pad, PAD_RT)) || keys[SDL_SCANCODE_TAB]);
        int new_speed = fast ? speed_setting : 1;
        if (new_speed != speed) {
            speed = new_speed; snes_setApuScale(s, 1.0 / speed);
            if (audio) SDL_ClearQueuedAudio(audio);
            carry = 0;
        }
        elapsed += dt > 0.08 ? 0.08 : dt;
        if (auto_setting) {
            autosave_time += dt > 0.08 ? 0.08 : dt;
            if (autosave_time > 60.0) autosave_time = 60.0;
        } else autosave_time = 0.0;
        if (elapsed < 1.0 / FPS) { SDL_Delay(1); continue; }
        int due = (int)(elapsed * FPS);
        if (due > 3) due = 3;
        elapsed -= due / FPS;
        if (elapsed >= 3.0 / FPS) elapsed = 0;
        /* Skip intermediate video renders, keeping the audio clock at normal speed. */
        for (int step = 0; step < due; step++) {
            for (int i = 0; i < speed; i++) {
                for (int b = 0; b < 12; b++) snes_setButtonState(s, 1, b, (input >> b) & 1);
                s->ppu->skipRender = i != speed-1 || step != due-1;
                snes_runFrame(s); mode_clock++;
                if (++frames % 120 == 0 && !withdrawal.stage) save_battery(s);
            }
            s->ppu->skipRender = false;
            double wanted = s->apu->dsp->sampleCount * (RATE / 32040.0) + carry;
            int out = (int)wanted; carry = wanted - out;
            if (out > 8192) out = 8192;
            if (out > 0) {
                snes_setSamples(s, samples, out);
                if (audio && SDL_GetQueuedAudioSize(audio) < RATE * 4 / 10)
                    SDL_QueueAudio(audio, samples, out * 4);
            }
        }
        if (withdrawn_count!=shown_withdrawals) { shown_withdrawals=withdrawn_count; notify(&menu,"UNIT WITHDREW - CASUAL BETA"); }
        if (withdrawal.stage==4 && !menu.open) { set_menu(&menu,1,audio); notify(&menu,"RETREAT ERROR - LOAD CASUAL BACKUP"); }
        if (auto_setting && !withdrawal.stage && autosave_time >= 60.0 && player_map(s)) {
            autosave_time = 0;
            notify(&menu, state_io(s, dir, 0, 1) ? "AUTO CHECKPOINT SAVED" : "AUTO SAVE FAILED");
        }
        if(!display_draw(renderer,texture,&display_fx,NULL)) { if(!display_failed)notify(&menu,"FILTER UNAVAILABLE - ORIGINAL");display_failed=1; } else display_failed=0;
        draw_overlay(renderer, &menu, s, dir, speed);
        SDL_RenderPresent(renderer);
    }
    if(!withdrawal.stage) save_battery(s);
    cpu_execHook=NULL;
    result = 0;
done:
    if (error) { SDL_Log("FE4: %s", error); SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "FE4 Enhanced Edition", error, window); }
    if (pad) SDL_GameControllerClose(pad);
    if (audio) SDL_CloseAudioDevice(audio);
    display_release(&display_fx);
    if (texture) SDL_DestroyTexture(texture);
    if (renderer) SDL_DestroyRenderer(renderer);
    if (window) SDL_DestroyWindow(window);
    if (s) snes_free(s);
    free(rom);
    SDL_Quit();
    return result;
}
