/* FE4 Enhanced Edition - Android SDL2 frontend, 0.9 alpha.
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
#include "ra_bridge.h"
#include <errno.h>

#define ROM_SHA1 "2b6eb74646a527ba293b0e004db3e0134a28dc6c"
#define ROM_BYTES (8 * 1024 * 1024)
#define RATE 48000
#define FPS 60.0988
static uint32_t wideBuf[FE4WIDE_W * 239];
static int16_t samples[8192 * 2];
static char savepath[1024];
static uint8_t *ra_original_rom;
static int ra_active;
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
/* Independent preferences. Keep the established quick saves and FE4QOL3
 * config readable by earlier builds. Menu controls never use these bindings. */
static int volume_setting=100, mute_setting=0, fast_audio_setting=1, stick_setting=1;
static int pad_bindings[PAD_BINDINGS]={
    SDL_CONTROLLER_BUTTON_A,SDL_CONTROLLER_BUTTON_X,SDL_CONTROLLER_BUTTON_BACK,SDL_CONTROLLER_BUTTON_START,
    SDL_CONTROLLER_BUTTON_DPAD_UP,SDL_CONTROLLER_BUTTON_DPAD_DOWN,SDL_CONTROLLER_BUTTON_DPAD_LEFT,SDL_CONTROLLER_BUTTON_DPAD_RIGHT,
    SDL_CONTROLLER_BUTTON_B,SDL_CONTROLLER_BUTTON_Y,SDL_CONTROLLER_BUTTON_LEFTSHOULDER,SDL_CONTROLLER_BUTTON_RIGHTSHOULDER,PAD_RT
};
static const int custom_actions[]={0,1,2,3,8,9,10,11,PAD_FF};
static const char *const custom_labels[]={"B","Y","SELECT","START","A","X","L","R","FAST FORWARD"};
#define CUSTOM_COUNT ((int)(sizeof custom_actions/sizeof custom_actions[0]))
static const int bind_options[]={
    SDL_CONTROLLER_BUTTON_A,SDL_CONTROLLER_BUTTON_B,SDL_CONTROLLER_BUTTON_X,SDL_CONTROLLER_BUTTON_Y,
    SDL_CONTROLLER_BUTTON_LEFTSHOULDER,SDL_CONTROLLER_BUTTON_RIGHTSHOULDER,PAD_LT,PAD_RT,
    SDL_CONTROLLER_BUTTON_LEFTSTICK,SDL_CONTROLLER_BUTTON_BACK,SDL_CONTROLLER_BUTTON_START
};
static const char *const bind_names[]={"BOTTOM FACE","RIGHT FACE","LEFT FACE","TOP FACE","L1","R1","L2","R2","L3","SELECT","START"};
#define BIND_COUNT ((int)(sizeof bind_options/sizeof bind_options[0]))
static int bind_index(int input) {
    for(int i=0;i<BIND_COUNT;i++)if(bind_options[i]==input)return i;
    return -1;
}
static const char *bind_name(int input) {
    int index=bind_index(input);return index>=0?bind_names[index]:"UNKNOWN";
}
static void front_defaults(void) {
    volume_setting=100;mute_setting=0;fast_audio_setting=1;stick_setting=1;
    memcpy(pad_bindings,PAD_DEFAULTS,sizeof pad_bindings);
}
static int control_apply(int row,int candidate) {
    if(row<0||row>=CUSTOM_COUNT||candidate<0||candidate>=BIND_COUNT)return 0;
    int action=custom_actions[row], input=bind_options[candidate], previous=pad_bindings[action];
    /* Swap conflicting assignments, keeping every logical button available. */
    for(int i=0;i<CUSTOM_COUNT;i++)if(custom_actions[i]!=action && pad_bindings[custom_actions[i]]==input)
        pad_bindings[custom_actions[i]]=previous;
    pad_bindings[action]=input;
    return 1;
}
static int audio_audible(int speed) {
    return !mute_setting && volume_setting>0 && (speed==1||fast_audio_setting);
}
static void audio_gain(int16_t *pcm,int samples_count) {
    if(volume_setting==100)return;
    for(int i=0;i<samples_count;i++)pcm[i]=(int16_t)((int32_t)pcm[i]*volume_setting/100);
}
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
/* A separate, atomically written preferences file. Bad or incomplete
 * new settings do not invalidate the older campaign / display config. */
static int front_path(char *path,size_t size) {
    int n=snprintf(path,size,"%s.frontend",configpath);return n>0&&(size_t)n<size;
}
static void load_front_config(void) {
    front_defaults();
    char path[1240],tag[16];
    if(!front_path(path,sizeof path))return;
    FILE *f=fopen(path,"r");if(!f)return;
    int volume,mute,fast_audio,stick,mapped[CUSTOM_COUNT],ok=0;
    if(fscanf(f,"%15s %d %d %d %d",tag,&volume,&mute,&fast_audio,&stick)==5 &&
       !strcmp(tag,"FRONT1") && volume>=0&&volume<=100 && volume%10==0 &&
       (mute==0||mute==1)&&(fast_audio==0||fast_audio==1)&&(stick==0||stick==1)) {
        ok=1;
        for(int i=0;i<CUSTOM_COUNT;i++) {
            if(fscanf(f,"%d",&mapped[i])!=1 || bind_index(mapped[i])<0) {ok=0;break;}
            for(int j=0;j<i;j++)if(mapped[i]==mapped[j])ok=0;
            if(!ok)break;
        }
    }
    fclose(f);if(!ok)return;
    volume_setting=volume;mute_setting=mute;fast_audio_setting=fast_audio;stick_setting=stick;
    for(int i=0;i<CUSTOM_COUNT;i++)pad_bindings[custom_actions[i]]=mapped[i];
}
static int save_front_config(void) {
    char path[1240],data[192];
    if(!front_path(path,sizeof path))return 0;
    int n=snprintf(data,sizeof data,"FRONT1 %d %d %d %d",volume_setting,mute_setting,fast_audio_setting,stick_setting);
    if(n<0||n>=(int)sizeof data)return 0;
    for(int i=0;i<CUSTOM_COUNT;i++) {
        int k=snprintf(data+n,sizeof data-(size_t)n," %d",pad_bindings[custom_actions[i]]);
        if(k<0||k>=(int)sizeof data-n)return 0;
        n+=k;
    }
    if(n+1>=(int)sizeof data)return 0;
    data[n++]='\n';data[n]=0;
    return write_atomic(path,data,(size_t)n);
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
 {'?',{14,17,1,2,4,0,4}}, {'+',{0,4,4,31,4,4,0}}, {'&',{12,18,20,8,21,18,13}}, {'%',{25,25,2,4,8,19,19}}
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
       M_HEAL, M_GOLD, M_EXP, M_VOLUME, M_MUTE, M_FAST_AUDIO, M_RESET_CONTROLS, M_COUNT };
enum { UI_ROOT, UI_CAMPAIGN, UI_SAVES, UI_DISPLAY, UI_GAMEPLAY, UI_ASSISTS,
       UI_AUDIO, UI_CONTROLS, UI_ACHIEVEMENTS, UI_DIFFICULTY, UI_DEATH, UI_BINDING, UI_ROOT_COUNT=9 };
enum { ACT_NONE, ACT_UP, ACT_DOWN, ACT_LEFT, ACT_RIGHT, ACT_OK, ACT_BACK, ACT_MENU };
typedef struct {
    int open, selected, confirm, block_buttons, display_menu, preview, startup;
    int page, root_selected, choice, flash_row, last_action, control_row;
    Uint32 flash, last_action_tick;
    char notice[64];
    Uint32 until;
} Overlay;
static void notify(Overlay *m, const char *str) {
    snprintf(m->notice, sizeof(m->notice), "%s", str);
    m->until = SDL_GetTicks() + 2800;
}
static int menu_action(const SDL_Event *e, SDL_GameController *pad) {
    if (e->type == SDL_KEYDOWN) {
        if(e->key.repeat) return ACT_NONE;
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
/* Original standalone interface: category navigation and an explicit
 * pending selection for difficulty, death rules and display presets. */
static const int campaign_rows[]={M_DIFFICULTY,M_DEATH};
static const int save_rows[]={M_SLOT,M_SAVE,M_LOAD};
static const int gameplay_rows[]={M_SPEED,M_AUTO};
static const int assist_rows[]={M_ASSIST,M_HEAL,M_GOLD,M_EXP};
static const int audio_rows[]={M_VOLUME,M_MUTE,M_FAST_AUDIO};
static const char *const root_labels[]={
    "RESUME GAME","CAMPAIGN","SAVE & LOAD","DISPLAY","GAMEPLAY","ASSISTS","AUDIO","CONTROLS","RETROACHIEVEMENTS"
};
static const int *page_rows(int page,int *count) {
    switch(page) {
    case UI_CAMPAIGN: *count=2; return campaign_rows;
    case UI_SAVES: *count=3; return save_rows;
    case UI_GAMEPLAY: *count=2; return gameplay_rows;
    case UI_ASSISTS: *count=4; return assist_rows;
    case UI_AUDIO: *count=3; return audio_rows;
    default: *count=0; return NULL;
    }
}
static void flash_row(Overlay *m,int row) {
    m->flash=SDL_GetTicks()+450; m->flash_row=row;
}
static void set_menu(Overlay *m, int open, SDL_AudioDeviceID audio) {
    m->open=open; m->confirm=0; m->display_menu=0;
    m->page=UI_ROOT; m->root_selected=0; m->selected=M_RESUME; m->flash=0;
    if(!open)m->block_buttons=1;
    if(audio) {SDL_ClearQueuedAudio(audio); SDL_PauseAudioDevice(audio,open);}
}
static void enter_page(Overlay *m,int page) {
    m->page=page; m->display_menu=page==UI_DISPLAY;
    m->confirm=0; m->flash=0; m->notice[0]=0;
    int count;
    const int *rows=page_rows(page,&count);
    if(count)m->selected=rows[0];
    if(page==UI_DISPLAY)m->preview=display_setting;
    if(page==UI_DIFFICULTY)m->choice=difficulty_setting;
    if(page==UI_DEATH)m->choice=casual_setting;
    if(page==UI_CONTROLS)m->control_row=0;
    if(page==UI_BINDING)m->choice=bind_index(pad_bindings[custom_actions[m->control_row]]);
}
static void back_page(Overlay *m) {
    int previous=m->page;
    if(previous==UI_DIFFICULTY || previous==UI_DEATH) {
        enter_page(m,UI_CAMPAIGN);
        m->selected=previous==UI_DIFFICULTY?M_DIFFICULTY:M_DEATH;
    } else if(previous==UI_BINDING) {
        int control_row=m->control_row;
        enter_page(m,UI_CONTROLS);m->control_row=control_row;
    } else enter_page(m,UI_ROOT);
}
static int ra_locked(void) {
    int rs=ra_state();
    return ra_active || rs==RA_READY || rs==RA_LOGIN_DIALOG || rs==RA_SIGNING_IN || rs==RA_LOADING;
}
static int ra_rules_ok(void) {
    return difficulty_setting==DIFF_NORMAL && !casual_setting && !assist_setting && !withdrawal.stage;
}
/* The RA session uses exactly the original ROM bytes, not the wide patch.
 * On success only, switch to account-specific battery data and hard reset.
 * No ordinary saves or preference files are overwritten by this operation. */
static int ra_enter_session(Snes *s,const char *dir) {
    if(!ra_original_rom || !ra_rules_ok() || !ra_user()[0] ||
       !s->cart || !s->cart->rom || s->cart->romSize!=ROM_BYTES ||
       snes_saveBattery(s,NULL)!=8192) return 0;
    char account[41],path[sizeof savepath];
    const char *user=ra_user();
    sha1((const uint8_t*)user,strlen(user),account);
    if(snprintf(path,sizeof path,"%s/ra-%s.srm",dir,account)>=(int)sizeof path)return 0;
    uint8_t battery[8192]={0};
    FILE *f=fopen(path,"rb");
    if(f){
        int ok=fread(battery,1,sizeof battery,f)==sizeof battery && fgetc(f)==EOF && !ferror(f);
        fclose(f);if(!ok)return 0;
    } else if(errno!=ENOENT)return 0;
    if(!snes_loadBattery(s,battery,sizeof battery))return 0;
    memcpy(s->cart->rom,ra_original_rom,ROM_BYTES);
    strcpy(savepath,path);
    snes_reset(s,true);
    s->ppu->wideExt=FE4WIDE_EXT;s->ppu->wideBuf=wideBuf;
    s->ppu->widePolicy=NULL;s->ppu->wideTile=NULL;s->ppu->wideCtx=NULL;
    memset(wideBuf,0,sizeof wideBuf);
    mode_update_hook();
    ra_active=1;ra_start();
    return 1;
}
static void resume_game(Overlay *m,Snes *s,const char *dir,SDL_AudioDeviceID audio) {
    if(m->startup && !ra_active) {
        int rs=ra_state();
        if(rs==RA_LOGIN_DIALOG||rs==RA_SIGNING_IN||rs==RA_LOADING){notify(m,"WAIT OR CANCEL RETROACHIEVEMENTS");return;}
        if(rs==RA_READY&&!ra_enter_session(s,dir)){notify(m,"RA SESSION FAILED - CHECK SAVE OR CANCEL");return;}
        if(rs==RA_ERROR)ra_disconnect();
    }
    if(withdrawal.stage==4) {notify(m,"LOAD A SAFE STATE"); return;}
    m->startup=0;set_menu(m,0,audio);
}
static void option_adjust(Overlay *m,int delta) {
    if(ra_locked()&&(m->selected==M_AUTO||m->selected==M_ASSIST)){
        notify(m,"LOCKED FOR RA SESSION");return;
    }
    if(m->selected==M_VOLUME||m->selected==M_MUTE||m->selected==M_FAST_AUDIO) {
        int previous_volume=volume_setting, previous_mute=mute_setting, previous_fast=fast_audio_setting;
        if(m->selected==M_VOLUME) {
            volume_setting+=delta*10;if(volume_setting<0)volume_setting=0;if(volume_setting>100)volume_setting=100;
        } else if(m->selected==M_MUTE)mute_setting=!mute_setting;
        else fast_audio_setting=!fast_audio_setting;
        if(save_front_config())flash_row(m,m->selected);
        else {
            volume_setting=previous_volume;mute_setting=previous_mute;fast_audio_setting=previous_fast;
            notify(m,"CONFIG SAVE FAILED");
        }
        return;
    }
    switch(m->selected) {
    case M_SLOT: slot_setting=(slot_setting+delta+SLOT_COUNT)%SLOT_COUNT;break;
    case M_SPEED: speed_setting=2+(speed_setting-2+delta+3)%3;break;
    case M_AUTO: auto_setting=!auto_setting;break;
    case M_ASSIST: assist_setting=!assist_setting;break;
    default:return;
    }
    if(save_config()) flash_row(m,m->selected);
    else notify(m,"CONFIG SAVE FAILED");
}
static int handle_menu(Overlay *m,int a,Snes *s,const char *dir,SDL_AudioDeviceID audio) {
    if(!a)return 0;
    /* Guard controllers that report the same physical press twice. */
    Uint32 now=SDL_GetTicks();
    if(a==m->last_action && (Uint32)(now-m->last_action_tick)<100)return 0;
    m->last_action=a; m->last_action_tick=now;
    if(!m->open) {if(a==ACT_MENU)set_menu(m,1,audio);return 0;}
    if(m->display_menu) {
        if(a==ACT_BACK || a==ACT_MENU) {back_page(m);return 0;}
        if(a==ACT_UP || a==ACT_LEFT) {m->preview=(m->preview+DISPLAY_COUNT-1)%DISPLAY_COUNT;m->flash=0;}
        if(a==ACT_DOWN || a==ACT_RIGHT) {m->preview=(m->preview+1)%DISPLAY_COUNT;m->flash=0;}
        if(a==ACT_OK) {
            display_setting=m->preview;
            if(save_config())flash_row(m,m->preview);
            else notify(m,"CONFIG SAVE FAILED");
        }
        return 0;
    }
    if (m->confirm) {
        if (a == ACT_MENU || a == ACT_BACK) { m->confirm = 0; return 0; }
        if (a != ACT_OK) return 0;
        int row = m->confirm - 1; m->confirm = 0;
        if(ra_locked()&&(row==M_DEATH||row==M_LOAD||row==M_SAVE||(row>=M_HEAL&&row<=M_EXP))){
            notify(m,"LOCKED FOR RA SESSION");return 0;
        }
        if (row == M_DEATH) {
            if ((!m->startup && (!player_map(s) || mode_word(s->ram,0x171a)!=0)) || withdrawal.stage || !casual_backup(s,dir) || (!m->startup && !state_io(s,dir,CASUAL_SLOT,1))) {
                notify(m,"CASUAL BACKUP FAILED"); return 0;
            }
            casual_setting=1; mode_update_hook();
            if(save_config()) {flash_row(m,m->choice);notify(m,"CASUAL BETA - BACKUP SAVED");}
            else notify(m,"CONFIG SAVE FAILED");
        } else if (row == M_SAVE) {
            if(state_io(s,dir,slot_setting,1)){flash_row(m,M_SAVE);notify(m,"STATE SAVED");}
            else notify(m,"SAVE FAILED");
        } else if (row == M_LOAD) {
            if (state_io(s, dir, slot_setting, 0)) {
                m->startup=0; set_menu(m, 0, audio); notify(m, "STATE LOADED"); return 1;
            }
            notify(m, "STATE MISSING OR INVALID");
        } else if(row==M_RESET_CONTROLS) {
            int previous[PAD_BINDINGS],previous_stick=stick_setting;
            memcpy(previous,pad_bindings,sizeof previous);
            memcpy(pad_bindings,PAD_DEFAULTS,sizeof pad_bindings);stick_setting=1;
            if(save_front_config()){flash_row(m,CUSTOM_COUNT+1);notify(m,"DEFAULT CONTROLS RESTORED");}
            else {memcpy(pad_bindings,previous,sizeof previous);stick_setting=previous_stick;notify(m,"CONFIG SAVE FAILED");}
        } else if (row >= M_HEAL && row <= M_EXP) {
            if (!assist_setting || !player_map(s)) { notify(m, "ASSISTS / PLAYER MAP ONLY"); return 0; }
            /* A spare recovery checkpoint is made before modifying game RAM. */
            if (!state_io(s, dir, RECOVERY_SLOT, 1)) { notify(m, "ASSIST BACKUP FAILED"); return 0; }
            int count = apply_assist(s, row == M_HEAL ? CHEAT_HEAL : row == M_GOLD ? CHEAT_GOLD : CHEAT_EXP);
            notify(m, count ? "ASSIST APPLIED - RECOVERY SAVED" : "NO VALID PLAYER UNITS");
        }
        return 0;
    }
    if(a==ACT_MENU) {
        if(m->startup) {if(m->page!=UI_ROOT)back_page(m);else notify(m,"SELECT BEGIN / CONTINUE");}
        else resume_game(m,s,dir,audio);
        return 0;
    }
    if(a==ACT_BACK) {
        if(m->page!=UI_ROOT)back_page(m);
        else if(!m->startup)resume_game(m,s,dir,audio);
        else notify(m,"SELECT BEGIN / CONTINUE");
        return 0;
    }
    if(m->page==UI_ROOT) {
        if(a==ACT_UP)m->root_selected=(m->root_selected+UI_ROOT_COUNT-1)%UI_ROOT_COUNT;
        if(a==ACT_DOWN)m->root_selected=(m->root_selected+1)%UI_ROOT_COUNT;
        if(a==ACT_OK || a==ACT_RIGHT) {
            if(m->root_selected==0) {if(a==ACT_OK)resume_game(m,s,dir,audio);}
            else enter_page(m,m->root_selected);
        }
        return 0;
    }
    if(m->page==UI_ACHIEVEMENTS) {
        if(a==ACT_OK){
            if(ra_active||!m->startup){notify(m,"RESTART APP TO CHANGE RA SESSION");return 0;}
            if(ra_state()==RA_UNAVAILABLE){notify(m,"RA UNAVAILABLE");return 0;}
            if(ra_locked()){ra_disconnect();return 0;}
            if(!ra_rules_ok()){notify(m,"REQUIRE NORMAL / CLASSIC / ASSISTS OFF");return 0;}
            ra_login();
        }
        return 0;
    }
    if(m->page==UI_CONTROLS) {
        int count=CUSTOM_COUNT+2;
        if(a==ACT_UP||a==ACT_DOWN) {
            m->control_row=(m->control_row+count+(a==ACT_UP?-1:1))%count;m->flash=0;
            return 0;
        }
        if(a==ACT_OK||a==ACT_LEFT||a==ACT_RIGHT) {
            if(m->control_row<CUSTOM_COUNT) {
                if(a!=ACT_LEFT)enter_page(m,UI_BINDING);
            } else if(m->control_row==CUSTOM_COUNT) {
                stick_setting=!stick_setting;
                if(save_front_config())flash_row(m,m->control_row);
                else {stick_setting=!stick_setting;notify(m,"CONFIG SAVE FAILED");}
            } else if(a==ACT_OK)m->confirm=M_RESET_CONTROLS+1;
        }
        return 0;
    }
    if(m->page==UI_BINDING) {
        if(a==ACT_UP||a==ACT_LEFT){m->choice=(m->choice+BIND_COUNT-1)%BIND_COUNT;m->flash=0;}
        if(a==ACT_DOWN||a==ACT_RIGHT){m->choice=(m->choice+1)%BIND_COUNT;m->flash=0;}
        if(a==ACT_OK) {
            int previous[PAD_BINDINGS];memcpy(previous,pad_bindings,sizeof previous);
            if(control_apply(m->control_row,m->choice)) {
                if(save_front_config()){flash_row(m,m->choice);notify(m,"CONTROL SAVED");}
                else {memcpy(pad_bindings,previous,sizeof previous);notify(m,"CONFIG SAVE FAILED");}
            }
        }
        return 0;
    }
    if(m->page==UI_DIFFICULTY || m->page==UI_DEATH) {
        int count=m->page==UI_DIFFICULTY?DIFF_COUNT:2;
        if(a==ACT_UP || a==ACT_LEFT){m->choice=(m->choice+count-1)%count;m->flash=0;}
        if(a==ACT_DOWN || a==ACT_RIGHT){m->choice=(m->choice+1)%count;m->flash=0;}
        if(a!=ACT_OK)return 0;
        if(ra_locked()){notify(m,"LOCKED FOR RA SESSION");return 0;}
        if(withdrawal.stage){notify(m,"WAIT OR LOAD RECOVERY");return 0;}
        if(m->page==UI_DIFFICULTY) {
            difficulty_setting=m->choice;mode_update_hook();
            if(save_config()){flash_row(m,m->choice);notify(m,"APPLIES TO NEXT BATTLE");}
            else notify(m,"CONFIG SAVE FAILED");
        } else {
            if(m->choice==casual_setting){flash_row(m,m->choice);return 0;}
            if(!m->startup && (!player_map(s)||mode_word(s->ram,0x171a)!=0)) {
                notify(m,"CHANGE ON PLAYER MAP");return 0;
            }
            if(m->choice){m->confirm=M_DEATH+1;return 0;}
            casual_setting=0;mode_update_hook();
            if(save_config())flash_row(m,m->choice);else notify(m,"CONFIG SAVE FAILED");
        }
        return 0;
    }
    int count; const int *rows=page_rows(m->page,&count);
    if(!rows||!count){enter_page(m,UI_ROOT);return 0;}
    int index=0; for(int i=0;i<count;i++)if(rows[i]==m->selected)index=i;
    if(a==ACT_UP || a==ACT_DOWN) {
        m->selected=rows[(index+count+(a==ACT_UP?-1:1))%count];m->flash=0;return 0;
    }
    if(a==ACT_LEFT || a==ACT_RIGHT) {
        if(a==ACT_RIGHT && (m->selected==M_DIFFICULTY || m->selected==M_DEATH))
            enter_page(m,m->selected==M_DIFFICULTY?UI_DIFFICULTY:UI_DEATH);
        else option_adjust(m,a==ACT_LEFT?-1:1);
        return 0;
    }
    if(a!=ACT_OK)return 0;
    if(ra_locked()&&(m->selected==M_SAVE||m->selected==M_LOAD||m->selected==M_ASSIST||m->selected==M_AUTO||(m->selected>=M_HEAL&&m->selected<=M_EXP))){
        notify(m,"LOCKED FOR RA SESSION");return 0;
    }
    if(m->selected==M_DIFFICULTY || m->selected==M_DEATH) {
        enter_page(m,m->selected==M_DIFFICULTY?UI_DIFFICULTY:UI_DEATH);
    } else if(m->selected==M_SLOT || m->selected==M_SPEED || m->selected==M_AUTO || m->selected==M_ASSIST || m->selected==M_VOLUME || m->selected==M_MUTE || m->selected==M_FAST_AUDIO) {
        option_adjust(m,1);
    } else if(m->selected==M_SAVE) {
        if(m->startup){notify(m,"BEGIN GAME FIRST");return 0;}
        if(slot_setting==0 || slot_setting>=RECOVERY_SLOT)notify(m,"SELECT MANUAL SLOT");
        else if(slot_exists(dir,slot_setting))m->confirm=M_SAVE+1;
        else if(state_io(s,dir,slot_setting,1)){flash_row(m,M_SAVE);notify(m,"STATE SAVED");}
        else notify(m,"SAVE FAILED");
    } else if(m->selected==M_LOAD) {
        if(slot_exists(dir,slot_setting))m->confirm=M_LOAD+1;
        else notify(m,"SLOT EMPTY");
    } else if(m->startup || !assist_setting || !player_map(s))notify(m,"ASSISTS / PLAYER MAP ONLY");
    else m->confirm=m->selected+1;
    return 0;
}
/* The gradient, frame, rules and highlights are rendered from rectangles;
 * no map, artwork or additional image resource is required. */
static void navy(SDL_Renderer *r,int x,int y,int w,int h) {
    for(int i=0;i<h;i+=4) {
        int t=((y+i)*255)/224;if(t>255)t=255;
        fill(r,x,y+i,w,i+4<=h?4:h-i,10+t*8/255,20+t*14/255,39+t*20/255,255);
    }
}
static void frame(SDL_Renderer *r,int x,int y,int w,int h,int bright) {
    Uint8 red=bright?219:101, green=bright?187:99, blue=bright?117:102;
    fill(r,x,y,w,1,red,green,blue,255);
    fill(r,x,y+h-1,w,1,red,green,blue,255);
    fill(r,x,y,1,h,red,green,blue,255);
    fill(r,x+w-1,y,1,h,red,green,blue,255);
}
static int flash_active(Overlay *m,int row) {
    return m->flash_row==row && (Sint32)(m->flash-SDL_GetTicks())>0;
}
static void menu_row(SDL_Renderer *r,Overlay *m,int x,int y,int w,int h,
                     const char *label,int cursor,int active,int disabled,int row) {
    if(cursor) {
        fill(r,x,y,w,h,39,74,119,255);
        frame(r,x,y,w,h,1);
    } else fill(r,x,y,w,h,16,31,52,255);
    if(active)fill(r,x+1,y+1,2,h-2,220,185,112,255);
    if(flash_active(m,row)) {
        unsigned remain=m->flash-SDL_GetTicks();
        Uint8 alpha=(Uint8)(remain>450?0:35+remain*100/450);
        fill(r,x+1,y+1,w-2,h-2,224,193,120,alpha);
        frame(r,x,y,w,h,1);
    }
    text5(r,x+8,y+(h-7)/2,1,label,disabled?130:active?255:230,disabled?139:active?225:237,disabled?151:active?165:245);
    if(active) {
        /* Gold indicator, separate from the blue browsing cursor. */
        fill(r,x+w-9,y+(h-4)/2,4,4,230,197,127,255);
    }
}
static const char *page_title(int page) {
    switch(page) {
    case UI_CAMPAIGN:return "CAMPAIGN";
    case UI_SAVES:return "SAVE / LOAD";
    case UI_DISPLAY:return "DISPLAY";
    case UI_GAMEPLAY:return "GAMEPLAY";
    case UI_ASSISTS:return "ASSISTS";
    case UI_AUDIO:return "AUDIO";
    case UI_CONTROLS:return "CONTROLS";
    case UI_ACHIEVEMENTS:return "ACHIEVEMENTS";
    case UI_BINDING:return "BIND CONTROL";
    case UI_DIFFICULTY:return "DIFFICULTY";
    case UI_DEATH:return "PERMADEATH";
    default:return "FE4 ENHANCED";
    }
}
static void slot_label(char *label,size_t n,const char *dir) {
    const char *used=slot_exists(dir,slot_setting)?"USED":"EMPTY";
    if(slot_setting==0)snprintf(label,n,"AUTO - %s",used);
    else if(slot_setting==RECOVERY_SLOT)snprintf(label,n,"RECOVERY - %s",used);
    else if(slot_setting==CASUAL_SLOT)snprintf(label,n,"CASUAL BACKUP - %s",used);
    else snprintf(label,n,"MANUAL %d - %s",slot_setting,used);
}
static void detail(SDL_Renderer *r,int x,int y,const char *a,const char *b) {
    text5(r,x,y,1,a,162,181,210);
    text5(r,x,y+11,1,b,247,223,171);
}
static void draw_overlay(SDL_Renderer *r,Overlay *m,Snes *s,const char *dir,int speeding) {
    SDL_SetRenderDrawBlendMode(r,SDL_BLENDMODE_BLEND);
    if(m->open) {
        if(m->display_menu) {
            /* Do not cover the existing fixed preview at (170,50,224,125). */
            navy(r,0,0,400,49);navy(r,0,49,169,128);
            navy(r,395,49,5,128);navy(r,0,177,400,47);
            frame(r,169,49,226,127,1);
            text5(r,12,10,2,"DISPLAY",247,223,171);
            text5(r,250,15,1,"FILTER PREVIEW",162,181,210);
            fill(r,10,31,380,1,164,140,93,255);
            for(int i=0;i<DISPLAY_COUNT;i++) {
                int y=39+i*25;
                menu_row(r,m,8,y,153,22,display_names[i],i==m->preview,i==display_setting,0,i);
            }
            text5(r,175,184,1,"ACTIVE:",162,181,210);
            text5(r,223,184,1,display_names[display_setting],247,223,171);
            text5(r,12,202,1,"D-PAD: PREVIEW  A: APPLY  B: BACK",190,205,225);
        } else {
            /* Opaque procedural background in setup and pause; game state stays paused. */
            navy(r,0,0,400,224);
            frame(r,5,5,390,214,0);
            fill(r,5,5,390,2,206,173,104,255);
            text5(r,15,13,2,page_title(m->page),247,223,171);
            text5(r,318,17,1,m->startup?"SETUP":"PAUSED",167,189,220);
            fill(r,15,35,370,1,164,140,93,255);
            if(m->page==UI_ROOT) {
                for(int i=0;i<UI_ROOT_COUNT;i++) {
                    const char *label=(i==0&&m->startup)?"BEGIN / CONTINUE":root_labels[i];
                    menu_row(r,m,15,43+i*16,175,15,label,i==m->root_selected,0,0,i);
                }
                fill(r,201,43,1,151,89,99,115,255);
                text5(r,214,46,1,"CURRENT SETTINGS",247,223,171);
                detail(r,214,61,"DIFFICULTY",difficulty_names[difficulty_setting]);
                detail(r,214,88,"PERMADEATH",casual_setting?"CASUAL BETA":"CLASSIC");
                detail(r,214,115,"DISPLAY",display_names[display_setting]);
                char speed[20];snprintf(speed,sizeof speed,"X%d / AUTO %s",speed_setting,(auto_setting&&!ra_active)?"ON":"OFF");
                detail(r,214,142,"FAST FORWARD",speed);
                char sound[24];
                if(mute_setting)strcpy(sound,"MUTED");else snprintf(sound,sizeof sound,"%d%%",volume_setting);
                detail(r,214,169,"AUDIO",sound);
                text5(r,15,202,1,m->startup?"D-PAD: SELECT  A: OPEN / START":"D-PAD: SELECT  A: OPEN  B/R3: RESUME",190,205,225);
            } else if(m->page==UI_ACHIEVEMENTS) {
                int rs=ra_state();
                text5(r,15,48,1,"RETROACHIEVEMENTS - CASUAL ONLY",247,223,171);
                text5(r,15,65,1,ra_status(),190,205,225);
                char account[48],progress[48];
                snprintf(account,sizeof account,"USER: %.36s",ra_user());
                for(char *p=account;*p;p++)if((unsigned char)*p<32||(unsigned char)*p>126)*p='?';
                if(ra_user()[0])text5(r,15,79,1,account,190,205,225);
                ra_summary(progress,sizeof progress);
                if(progress[0])text5(r,15,93,1,progress,247,223,171);
                const char *label=ra_active?"SESSION ACTIVE":!m->startup?"RESTART APP TO SIGN IN":
                    rs==RA_UNAVAILABLE?"NOT AVAILABLE":ra_locked()?"CANCEL / DISCONNECT":"SIGN IN";
                menu_row(r,m,15,111,370,23,label,1,ra_active,!m->startup||rs==RA_UNAVAILABLE,0);
                text5(r,15,143,1,"NORMAL / CLASSIC / ASSISTS OFF REQUIRED",162,181,210);
                text5(r,15,156,1,"ORIGINAL ROM - WIDESCREEN PATCH OFF",162,181,210);
                text5(r,15,169,1,"SEPARATE BATTERY SAVE - NO QUICK STATES",162,181,210);
                text5(r,15,182,1,"LOGIN IS NOT SAVED",162,181,210);
                text5(r,15,202,1,"A: SELECT  B: BACK",190,205,225);
            } else if(m->page==UI_CONTROLS) {
                for(int i=0;i<CUSTOM_COUNT+2;i++) {
                    char label[40];
                    if(i<CUSTOM_COUNT)snprintf(label,sizeof label,"%s: %s",custom_labels[i],bind_name(pad_bindings[custom_actions[i]]));
                    else if(i==CUSTOM_COUNT)snprintf(label,sizeof label,"LEFT STICK: %s",stick_setting?"ON":"OFF");
                    else strcpy(label,"RESTORE DEFAULTS");
                    menu_row(r,m,15,42+i*14,228,13,label,i==m->control_row,0,0,i);
                }
                fill(r,254,43,1,151,89,99,115,255);
                text5(r,264,48,1,"GAMEPLAY ONLY",247,223,171);
                text5(r,264,73,1,"D-PAD AND R3",162,181,210);
                text5(r,264,87,1,"REMAIN FIXED",162,181,210);
                text5(r,264,110,1,"L2+R2: MENU",162,181,210);
                text5(r,264,135,1,"DUPLICATE BUTTON",162,181,210);
                text5(r,264,149,1,"SWAPS BINDINGS",162,181,210);
                text5(r,15,202,1,"D-PAD: SELECT  A: EDIT  B: BACK",190,205,225);
            } else if(m->page==UI_BINDING) {
                int active=bind_index(pad_bindings[custom_actions[m->control_row]]);
                for(int i=0;i<BIND_COUNT;i++)
                    menu_row(r,m,15,42+i*14,175,13,bind_names[i],i==m->choice,i==active,0,i);
                fill(r,201,43,1,151,89,99,115,255);
                detail(r,214,46,"ACTION",custom_labels[m->control_row]);
                detail(r,214,74,"ACTIVE",bind_names[active]);
                detail(r,214,102,"SELECTED",bind_names[m->choice]);
                for(int i=0;i<CUSTOM_COUNT;i++)if(i!=m->control_row && pad_bindings[custom_actions[i]]==bind_options[m->choice]) {
                    detail(r,214,140,"WILL SWAP WITH",custom_labels[i]);
                    break;
                }
                text5(r,15,202,1,"D-PAD: SELECT  A: APPLY  B: BACK",190,205,225);
            } else if(m->page==UI_DIFFICULTY || m->page==UI_DEATH) {
                int diff=m->page==UI_DIFFICULTY;
                int count=diff?DIFF_COUNT:2;
                int active=diff?difficulty_setting:casual_setting;
                const char *deaths[]={"CLASSIC","CASUAL BETA"};
                for(int i=0;i<count;i++)
                    menu_row(r,m,15,45+i*29,175,25,diff?difficulty_names[i]:deaths[i],i==m->choice,i==active,0,i);
                fill(r,201,43,1,151,89,99,115,255);
                detail(r,214,51,"ACTIVE",diff?difficulty_names[active]:deaths[active]);
                if(diff) {
                    const char *desc[]={"LESS PUNISHING","ORIGINAL BALANCE","STRONGER FOES","TOUGHEST FOES"};
                    text5(r,214,87,1,desc[m->choice],230,237,245);
                    text5(r,214,111,1,"NEXT BATTLE ONLY",162,181,210);
                } else {
                    text5(r,214,87,1,m->choice?"RETREAT ON DEFEAT":"PERMANENT UNIT LOSS",230,237,245);
                    if(m->choice)text5(r,214,107,1,"EXPERIMENTAL MODE",247,223,171);
                    text5(r,214,131,1,"CHANGE ON PLAYER MAP",162,181,210);
                }
                text5(r,15,202,1,"D-PAD: SELECT  A: APPLY  B: BACK",190,205,225);
            } else {
                int count;const int *rows=page_rows(m->page,&count);
                char labels[M_COUNT][42]={{0}};
                strcpy(labels[M_SAVE],"SAVE STATE");strcpy(labels[M_LOAD],"LOAD STATE");
                snprintf(labels[M_DIFFICULTY],42,"DIFFICULTY: %s",difficulty_names[difficulty_setting]);
                snprintf(labels[M_DEATH],42,"PERMADEATH: %s",casual_setting?"CASUAL BETA":"CLASSIC");
                char slot[32];slot_label(slot,sizeof slot,dir);snprintf(labels[M_SLOT],42,"SLOT: %s",slot);
                snprintf(labels[M_SPEED],42,"FAST FORWARD: X%d",speed_setting);
                snprintf(labels[M_AUTO],42,"AUTO CHECKPOINT: %s",auto_setting?"ON":"OFF");
                snprintf(labels[M_ASSIST],42,"ASSISTS: %s",assist_setting?"ON":"OFF");
                snprintf(labels[M_VOLUME],42,"MASTER VOLUME: %d%%",volume_setting);
                snprintf(labels[M_MUTE],42,"MUTE: %s",mute_setting?"ON":"OFF");
                snprintf(labels[M_FAST_AUDIO],42,"FAST FORWARD AUDIO: %s",fast_audio_setting?"ON":"OFF");
                strcpy(labels[M_HEAL],"HEAL PLAYER ARMY");strcpy(labels[M_GOLD],"GOLD 50000 / UNIT");strcpy(labels[M_EXP],"EXP 99 / UNIT");
                for(int i=0;i<count;i++) {
                    int row=rows[i];
                    int disabled=(row==M_SAVE&&(m->startup||!slot_setting||slot_setting>=RECOVERY_SLOT))||
                        (row>=M_HEAL&&row<=M_EXP&&(m->startup||!assist_setting||!player_map(s)))||
                        (ra_locked()&&(row==M_SAVE||row==M_LOAD||row==M_AUTO||row==M_ASSIST||row==M_DIFFICULTY||row==M_DEATH||(row>=M_HEAL&&row<=M_EXP)));
                    menu_row(r,m,15,45+i*32,228,27,labels[row],row==m->selected,0,disabled,row);
                }
                fill(r,254,43,1,141,89,99,115,255);
                if(m->page==UI_CAMPAIGN) {
                    text5(r,264,51,1,"DIFFICULTY AND",162,181,210);
                    text5(r,264,67,1,"PERMADEATH ARE",162,181,210);
                    text5(r,264,83,1,"INDEPENDENT",247,223,171);
                } else if(m->page==UI_SAVES) {
                    text5(r,264,51,1,"QUICK STATES",247,223,171);
                    text5(r,264,75,1,"MANUAL SLOTS 1-3",162,181,210);
                    text5(r,264,91,1,"AUTO / RECOVERY",162,181,210);
                    text5(r,264,107,1,"LOAD ONLY",162,181,210);
                } else if(m->page==UI_GAMEPLAY) {
                    text5(r,264,51,1,"HOLD TO SPEED UP",247,223,171);
                    text5(r,264,64,1,bind_name(pad_bindings[PAD_FF]),247,223,171);
                    text5(r,264,86,1,"AUTO CHECKPOINT",162,181,210);
                    text5(r,264,100,1,"ON PLAYER MAP",162,181,210);
                } else if(m->page==UI_AUDIO) {
                    text5(r,264,51,1,"MASTER OUTPUT",247,223,171);
                    text5(r,264,75,1,"LEFT / RIGHT",162,181,210);
                    text5(r,264,91,1,"ADJUST VOLUME",162,181,210);
                    text5(r,264,115,1,"SOUND RESUMES",162,181,210);
                    text5(r,264,131,1,"AFTER PAUSE",162,181,210);
                } else if(m->page==UI_ASSISTS) {
                    text5(r,264,51,1,"OPTIONAL ASSISTS",247,223,171);
                    text5(r,264,75,1,"PLAYER MAP ONLY",162,181,210);
                    text5(r,264,91,1,"RECOVERY SAVED",162,181,210);
                    text5(r,264,107,1,"BEFORE APPLYING",162,181,210);
                }
                text5(r,15,202,1,"D-PAD: SELECT / CHANGE  A: OK  B: BACK",190,205,225);
            }
            if(m->confirm) {
                fill(r,0,0,400,224,0,0,0,140);
                navy(r,48,66,304,92);frame(r,48,66,304,92,1);
                int row=m->confirm-1;
                const char *q=row==M_RESET_CONTROLS?"RESTORE DEFAULT CONTROLS?":row==M_DEATH?"ENABLE EXPERIMENTAL CASUAL?":row==M_SAVE?"OVERWRITE THIS SLOT?":row==M_LOAD?"LOAD SELECTED STATE?":"APPLY ASSIST TO ALL UNITS?";
                text5(r,60,80,1,q,245,224,175);
                if(row==M_RESET_CONTROLS)text5(r,60,102,1,"ONLY CONTROL BINDINGS RESET",195,210,221);
                else if(row==M_DEATH)text5(r,60,102,1,"CASUAL BACKUP WILL BE SAVED",195,210,221);
                else if(row>=M_HEAL&&row<=M_EXP)text5(r,60,102,1,"RECOVERY SLOT WILL HOLD BACKUP",195,210,221);
                else if(row==M_LOAD)text5(r,60,102,1,"UNSAVED PROGRESS WILL BE LOST",195,210,221);
                text5(r,60,138,1,"A: YES    B: CANCEL",222,232,240);
            }
        }
    }
    if(m->notice[0] && (Sint32)(m->until-SDL_GetTicks())>0) {
        int w=(int)strlen(m->notice)*6+14;if(w>390)w=390;
        int y=m->open?211:9;
        fill(r,(400-w)/2,y,w,13,8,14,24,245);
        text5(r,(400-w)/2+7,y+2,1,m->notice,244,223,170);
    } else if(speeding>1 && !m->open) {
        char label[12];snprintf(label,sizeof label,"X%d SPEED",speeding);
        fill(r,341,6,53,12,8,14,24,220);text5(r,345,8,1,label,244,223,170);
    }
    SDL_SetRenderDrawBlendMode(r,SDL_BLENDMODE_NONE);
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
        if (k[keys[b]] || (g && pad_input_down(g, pad_bindings[b]))) mask |= 1u << b;
    if (g && stick_setting) {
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
    load_front_config();
    FILE *f = fopen(rompath, "rb");
    if (!f) { error = "Copy your Project Naga ROM to app storage as fe4-naga.sfc (ADB in this alpha)."; goto done; }
    rom = malloc(ROM_BYTES);
    size_t n = rom ? fread(rom, 1, ROM_BYTES, f) : 0;
    int extra = fgetc(f); fclose(f);
    if (n != ROM_BYTES || extra != EOF) { error = "Expected the 8 MiB headerless Project Naga ROM."; goto done; }
    char hash[41]; sha1(rom, ROM_BYTES, hash);
    if (strcmp(hash, ROM_SHA1)) { error = "ROM SHA-1 does not match the supported Project Naga build."; goto done; }
    #ifdef FE4_ENABLE_RA
    ra_original_rom=malloc(ROM_BYTES);
    if(ra_original_rom)memcpy(ra_original_rom,rom,ROM_BYTES);
#endif
    if (!fe4wide_patchRom(rom, ROM_BYTES)) { error = "Widescreen patch failed."; goto done; }
    s = snes_init();
    if (!s || !snes_loadRom(s, rom, ROM_BYTES)) { error = "ROM load failed."; goto done; }
    free(rom); rom = NULL;
    ra_init(s,ra_original_rom,ROM_BYTES);
    load_battery(s);
    if(casual_setting && !casual_backup(s,dir)) casual_setting=0;
    mode_update_hook();
    fe4wide_attach(s, wideBuf);
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");
    window = SDL_CreateWindow("FE4 Enhanced Edition - 0.9 alpha", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, FE4WIDE_W, 224, SDL_WINDOW_FULLSCREEN_DESKTOP);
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
        ra_pump();
        const char *ra_msg=ra_notice();
        if(ra_msg)notify(&menu,ra_msg);
        Uint64 now = SDL_GetPerformanceCounter();
        double dt = (double)(now - last) / (double)freq; last = now;
        if (paused) { elapsed = 0; SDL_Delay(20); continue; }
        /* R3 or F1/Esc opens the menu, with L2+R2 as a handheld fallback. */
        int chord = pad && pad_input_down(pad, PAD_LT) && pad_input_down(pad, PAD_RT);
        if(chord && !trigger_chord) handle_menu(&menu,ACT_MENU,s,dir,audio);
        trigger_chord = chord;
        uint16_t input = buttons(pad);
        if (menu.block_buttons && !input && !chord && !(pad && pad_input_down(pad,pad_bindings[PAD_FF]))) menu.block_buttons = 0;
        if (menu.open) {
            elapsed = 0; carry = 0;
            int applied=display_setting; if(menu.display_menu) display_setting=menu.preview;
            SDL_Rect preview_rect={170,50,224,125};
            int drawn=1;
            if(menu.display_menu) drawn=display_draw(renderer,texture,&display_fx,&preview_rect);
            else {
                /* SDL logical scaling may leave letterbox pixels outside the viewport.
                 * Clear the whole backbuffer every frame, not just the menu rectangle. */
                SDL_SetRenderDrawColor(renderer,0,0,0,255);
                SDL_RenderClear(renderer);
            }
            display_setting=applied;
            if(!drawn) { if(!display_failed)notify(&menu,"FILTER UNAVAILABLE - ORIGINAL");display_failed=1; } else display_failed=0;
            draw_overlay(renderer, &menu, s, dir, 1);
            SDL_RenderPresent(renderer); SDL_Delay(16); continue;
        }
        if (menu.block_buttons) input = 0;
        const Uint8 *keys = SDL_GetKeyboardState(NULL);
        int fast = !menu.block_buttons && ((pad && pad_input_down(pad, pad_bindings[PAD_FF])) || keys[SDL_SCANCODE_TAB]);
        int new_speed = fast ? speed_setting : 1;
        if (new_speed != speed) {
            speed = new_speed; snes_setApuScale(s, 1.0 / speed);
            if (audio) SDL_ClearQueuedAudio(audio);
            carry = 0;
        }
        elapsed += dt > 0.08 ? 0.08 : dt;
        if (auto_setting && !ra_active) {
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
                snes_runFrame(s); mode_clock++; if(ra_active)ra_frame();
                if (++frames % 120 == 0 && !withdrawal.stage) save_battery(s);
            }
            s->ppu->skipRender = false;
            double wanted = s->apu->dsp->sampleCount * (RATE / 32040.0) + carry;
            int out = (int)wanted; carry = wanted - out;
            if (out > 8192) out = 8192;
            if (out > 0) {
                snes_setSamples(s, samples, out);
                if(audio && audio_audible(speed) && SDL_GetQueuedAudioSize(audio)<RATE*4/10) {
                    audio_gain(samples,out*2);
                    SDL_QueueAudio(audio,samples,out*4);
                }
            }
        }
        if (withdrawn_count!=shown_withdrawals) { shown_withdrawals=withdrawn_count; notify(&menu,"UNIT WITHDREW - CASUAL BETA"); }
        if (withdrawal.stage==4 && !menu.open) { set_menu(&menu,1,audio); notify(&menu,"RETREAT ERROR - LOAD CASUAL BACKUP"); }
        if (auto_setting && !ra_active && !withdrawal.stage && autosave_time >= 60.0 && player_map(s)) {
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
    ra_shutdown();
    free(ra_original_rom);
    if (s) snes_free(s);
    free(rom);
    SDL_Quit();
    return result;
}
