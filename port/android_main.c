/* FE4 Enhanced Edition - Android SDL2 frontend, 0.9.7 alpha (consolidated frontend and renderer update).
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
#include <unistd.h>
#include "app_features.h"

#define ROM_SHA1 "2b6eb74646a527ba293b0e004db3e0134a28dc6c"
#define ROM_BYTES (8 * 1024 * 1024)
#define RATE 48000
#define FPS 60.0988
/* The core clock is independent of the display refresh rate. Work in
 * fractional native frames and allow a tiny early launch, preserving the
 * signed remainder so the allowance cannot accumulate into a speedup. */
#define PACER_EARLY_SECONDS 0.00075
typedef struct { double credit; } FramePacer;
static void pacer_reset(FramePacer *p) { p->credit=0.0; }
static int pacer_step(FramePacer *p,double seconds) {
    if(seconds<0.0)seconds=0.0;
    if(seconds>0.08)seconds=0.08;
    p->credit+=seconds*FPS;
    double ready=p->credit+PACER_EARLY_SECONDS*FPS;
    if(ready<1.0)return 0;
    int due=(int)ready;
    p->credit-=due;
    /* Bounded catch-up after stalls; never fast-forward seconds of game
     * or enqueue a burst of stale audio after an interruption. */
    return due>3?3:due;
}
static Uint32 pacer_wait_ms(const FramePacer *p,double work_seconds) {
    double ms=((1.0-p->credit)/FPS-PACER_EARLY_SECONDS-work_seconds)*1000.0;
    /* Keep polling controller/touch/Android events every few milliseconds.
     * Leave the last millisecond to the high-resolution clock; no spin loop. */
    if(ms>5.0)return 4;
    if(ms>2.0)return (Uint32)(ms-1.0);
    return 1;
}
static Uint32 menu_wait_ms(double work_seconds) {
    double ms=(1.0/60.0-work_seconds)*1000.0;
    return ms>=1.0?(Uint32)ms:0;
}
static uint32_t wideBuf[FE4WIDE_W * 239];
static int16_t samples[8192 * 2];
static char savepath[1024];
static uint8_t *ra_original_rom;
static int ra_active;
static char ra_session_account[41];
/* Original frontend display presets. Not imported third-party shaders.
 * Effects are applied only to the video output, never to game state.
 */
enum { DISPLAY_ORIGINAL, DISPLAY_CRT_LIGHT, DISPLAY_CRT_CLASSIC,
       DISPLAY_CRT_PRO, DISPLAY_CRT_ADVANCED, DISPLAY_SMOOTH, DISPLAY_COUNT };
static int display_setting=DISPLAY_ORIGINAL;
static int vsync_setting=1, vsync_effective=-1, vsync_pending=0;
static const char *const vsync_names[2]={"OFF","ON"};
/* SDL 2.0.18+ supports toggling the existing renderer, so textures,
 * controller state and emulation never need to be recreated. */
static int apply_video_sync(SDL_Renderer *renderer) {
    int rc=SDL_RenderSetVSync(renderer,vsync_setting);
    vsync_effective=rc==0?vsync_setting:-1;
    if(rc!=0)SDL_Log("VSync request unavailable: %s",SDL_GetError());
    return rc==0;
}
static int crt_intensity=100, touch_mode=0, touch_size=100, touch_opacity=50, vibration=0;
static const char *const touch_modes[]={"AUTO","ON","OFF"};
static const char *const display_names[DISPLAY_COUNT]={
    "ORIGINAL PIXEL","CRT LIGHT","CRT CLASSIC","CRT PROFESSIONAL","CRT ADVANCED","HD SMOOTH"
};
#define DISPLAY_H 224
#define DISPLAY_W FE4WIDE_W
/* Output-only framing. Never reconstruct or modify the emulated scene.
 * Default preserves the existing full buffer, including intentional borders. */
enum { FIT_ORIGINAL, FIT_ADAPTIVE, FIT_COUNT };
static int screen_fit_setting=FIT_ORIGINAL, fit_map_frame=0;
static int fit_left_limit=0, fit_right_limit=0;
static const char *const fit_names[FIT_COUNT]={"ORIGINAL","ADAPTIVE"};
static const char *const fit_codes[FIT_COUNT]={"original\n","adaptive\n"};
static int display_blank_column(const uint32_t *pixels,int x) {
    for(int y=0;y<DISPLAY_H;y++)if(pixels[y*DISPLAY_W+x]&0x00ffffffu)return 0;
    return 1;
}
/* Only remove black columns geometrically outside the map. Preserve every
 * nonblack pixel and all 256 native columns. Center the remaining image at
 * its original scale, even when both edges have margins or just one pixel. */
static int display_fit_rects(const uint32_t *pixels,int mode,SDL_Rect *src,SDL_Rect *dst) {
    *src=(SDL_Rect){0,0,DISPLAY_W,DISPLAY_H};*dst=*src;
    if(mode!=FIT_ADAPTIVE)return 0;
    int l=0,r=0;
    while(l<FE4WIDE_EXT&&l<fit_left_limit&&display_blank_column(pixels,l))l++;
    while(r<FE4WIDE_EXT&&r<fit_right_limit&&display_blank_column(pixels,DISPLAY_W-1-r))r++;
    if(l==0&&r==0)return 0;
    src->x=l;src->w-=l+r;
    dst->w=src->w;dst->x=(DISPLAY_W-dst->w)/2;
    return 1;
}
#include "fe4_preview.inc"
static uint32_t display_smooth[DISPLAY_W*2*DISPLAY_H*2];
static uint32_t display_glow[DISPLAY_W*DISPLAY_H];

typedef struct {
    SDL_Texture *mask, *smooth;
    int preset, w, h, mask_ok, failed, intensity;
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
        if(max>v && max>140) v+=(max-v)*crt_intensity/1600;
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
    r=255-(255-r)*crt_intensity/100;g=255-(255-g)*crt_intensity/100;b=255-(255-b)*crt_intensity/100;
    if(r<0)r=0;if(g<0)g=0;if(b<0)b=0;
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
    if(fx->preset==preset && fx->w==w && fx->h==h && fx->intensity==crt_intensity)return fx->mask_ok;
    if(fx->mask){SDL_DestroyTexture(fx->mask);fx->mask=NULL;}
    fx->preset=preset;fx->intensity=crt_intensity;fx->w=w;fx->h=h;fx->mask_ok=0;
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
    SDL_Rect crop, fitted, scaled_crop, mask_crop;
    const SDL_Rect *target=dst;
    const SDL_Rect *base_src=NULL,*selected_src=NULL,*mask_src=NULL;
    if(!dst && fit_map_frame && !ra_active && display_fit_rects(source,screen_fit_setting,&crop,&fitted)) {
        target=&fitted;base_src=&crop;
    }
    const uint32_t *pixels=source;
    int crt=crt_intensity>0 && p>=DISPLAY_CRT_LIGHT && p<=DISPLAY_CRT_ADVANCED;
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
        if(ok && crt && p==DISPLAY_CRT_ADVANCED) {
            display_advanced_pixels(source,display_glow,DISPLAY_W,DISPLAY_H);pixels=display_glow;
        }
        int scale=ok && crt && (p==DISPLAY_CRT_CLASSIC||p==DISPLAY_CRT_ADVANCED)?SDL_ScaleModeLinear:SDL_ScaleModeNearest;
        if(SDL_SetTextureScaleMode(base,scale)!=0)ok=0;
        if(SDL_UpdateTexture(base,NULL,pixels,DISPLAY_W*4)!=0)ok=0;
    }
    selected_src=base_src;
    if(base_src && selected==fx->smooth) {
        scaled_crop=(SDL_Rect){crop.x*2,crop.y*2,crop.w*2,crop.h*2};selected_src=&scaled_crop;
    }
    /* Keep the CRT raster in screen space rather than squeezing it with the image. */
    if(base_src && crt && ok && fitted.w!=DISPLAY_W) {
        int start=(int)((int64_t)fitted.x*fx->w/DISPLAY_W);
        int end=(int)((int64_t)(fitted.x+fitted.w)*fx->w/DISPLAY_W);
        if(end>start){mask_crop=(SDL_Rect){start,0,end-start,fx->h};mask_src=&mask_crop;}
    }
    SDL_SetRenderDrawColor(renderer,0,0,0,255);
    if(dst) SDL_SetRenderDrawColor(renderer,10,25,49,255);
    SDL_RenderClear(renderer);
    if(ok && SDL_RenderCopy(renderer,selected,selected_src,target)!=0)ok=0;
    if(ok && crt && SDL_RenderCopy(renderer,fx->mask,mask_src,target)!=0)ok=0;
    if(!ok) {
        SDL_SetTextureScaleMode(base,SDL_ScaleModeNearest);
        SDL_UpdateTexture(base,NULL,source,DISPLAY_W*4);
        SDL_RenderClear(renderer);SDL_RenderCopy(renderer,base,base_src,target);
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
/* RA states are isolated by the active account and include bounded SDK progress.
 * Only the ordinary offline format uses recovery and pre-Casual slots. */
#define RA_STATE_HEADER 176
#define RA_PROGRESS_MAX (4*1024*1024)
static const uint8_t ra_state_magic[8]={'F','E','4','R','A','0','0','1'};
static const char *state_failure="STATE MISSING OR INVALID";
static int ra_locked(void);
static int ra_rules_ok(void);
static int ra_casual_states(void){
    if(!ra_active||ra_mode()!=RA_MODE_CASUAL||!ra_can_state()||!ra_rules_ok()||!ra_user()[0]||!ra_session_account[0])return 0;
    char account[41];
    const char *user=ra_user();sha1((const uint8_t*)user,strlen(user),account);
    return !strcmp(account,ra_session_account);
}
static int states_allowed(void){return !ra_locked()||ra_casual_states();}
static void state_put32(uint8_t *p,uint32_t n){for(int i=0;i<4;i++)p[i]=(uint8_t)(n>>(8*i));}
static uint32_t state_get32(const uint8_t *p){return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);}
static int ra_state_io(Snes *s,const char *path,int saving){
    if(!ra_casual_states()||withdrawal.stage)return 0;
    int core=snes_saveState(s,NULL);
    size_t progress=ra_progress_size();
    if(core<=0||core>QSTATE_MAX||!progress||progress>RA_PROGRESS_MAX)return 0;
    uint8_t battery[8192];char battery_hash[41],hash[41];
    if(snes_saveBattery(s,NULL)!=(int)sizeof battery||snes_saveBattery(s,battery)!=(int)sizeof battery)return 0;
    sha1(battery,sizeof battery,battery_hash);
    uint8_t *d=NULL,*rollback=NULL,*old_progress=NULL;
    int ok=0;
    if(saving){
        size_t total=RA_STATE_HEADER+(size_t)core+progress;
        d=malloc(total);if(!d)return 0;
        memcpy(d,ra_state_magic,8);memcpy(d+8,ROM_SHA1,40);
        memcpy(d+48,ra_session_account,40);
        state_put32(d+88,(uint32_t)core);state_put32(d+92,(uint32_t)progress);
        memcpy(d+136,battery_hash,40);
        if(snes_saveState(s,d+RA_STATE_HEADER)==core&&ra_progress_save(d+RA_STATE_HEADER+core,progress)){
            sha1(d+RA_STATE_HEADER,(size_t)core+progress,hash);memcpy(d+96,hash,40);
            ok=write_atomic(path,d,total);
        }
    }else{
        FILE *f=fopen(path,"rb");if(!f)return 0;
        uint8_t head[RA_STATE_HEADER];
        int read_ok=fread(head,1,sizeof head,f)==sizeof head;
        uint32_t stored_core=read_ok?state_get32(head+88):0;
        uint32_t stored_progress=read_ok?state_get32(head+92):0;
        if(read_ok&&stored_core==(uint32_t)core&&stored_progress>0&&stored_progress<=RA_PROGRESS_MAX&&
           !memcmp(head,ra_state_magic,8)&&!memcmp(head+8,ROM_SHA1,40)&&!memcmp(head+48,ra_session_account,40)){
            size_t payload=(size_t)stored_core+stored_progress;
            d=malloc(payload);
            if(d&&fread(d,1,payload,f)==payload&&fgetc(f)==EOF&&!ferror(f)){
                sha1(d,payload,hash);
                if(!memcmp(hash,head+96,40)){
                    if(memcmp(battery_hash,head+136,40)){
                        /* In-game SRAM is never silently rewound. Mixing a checkpoint
                         * with different SRAM could misinterpret achievement progress. */
                        state_failure="RA SAVE CHANGED - CHECKPOINT NOT LOADED";
                    }else{
                        rollback=malloc((size_t)core);old_progress=malloc(progress);
                        if(rollback&&old_progress&&snes_saveState(s,rollback)==core&&ra_progress_save(old_progress,progress)){
                            ok=snes_loadState(s,d,core);
                            if(ok){
                                uint8_t loaded_battery[8192];
                                ok=snes_saveBattery(s,loaded_battery)==(int)sizeof loaded_battery&&!memcmp(loaded_battery,battery,sizeof battery);
                            }
                            if(ok)ok=ra_progress_load(d+core,stored_progress);
                            if(!ok){
                                int restored=snes_loadState(s,rollback,core);
                                if(!snes_loadBattery(s,battery,sizeof battery))restored=0;
                                if(!ra_progress_load(old_progress,progress))restored=0;
                                if(!restored){ra_stop_tracking();state_failure="RA RESTORE FAILED - RESTART APP";}
                                else state_failure="RA STATE INVALID - ORIGINAL RESTORED";
                            }
                        }
                    }
                }
            }
        }
        fclose(f);
    }
    if(ok&&!saving){withdrawal=(Withdrawal){0};mode_update_hook();s->ppu->skipRender=false;s->apu->dsp->sampleCount=0;}
    free(d);free(rollback);free(old_progress);
    return ok;
}
static int state_path(const char *dir, int slot, char path[1200]) {
    if (slot < 0 || slot >= SLOT_COUNT) return 0;
    if(ra_locked()){
        if(!ra_casual_states()||slot>MANUAL_SLOTS)return 0;
        int n=snprintf(path,1200,"%s/ra-%s.qs%d",dir,ra_session_account,slot);
        return n>=0&&n<1200;
    }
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
static int state_io_inner(Snes *s, const char *dir, int slot, int saving) {
    char path[1200], hash[41];
    state_failure="STATE MISSING OR INVALID";
    if(!states_allowed()||!state_path(dir,slot,path)||(saving&&withdrawal.stage))return 0;
    if(ra_active)return ra_state_io(s,path,saving);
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
#define THUMB_W 100
#define THUMB_H 56
#define THUMB_HEADER 48
static unsigned thumb_revision;
static int thumb_path(const char *dir,int slot,char path[1240],char hash[40]){
    char statefile[1200];uint8_t header[RA_STATE_HEADER];
    if(!state_path(dir,slot,statefile))return 0;
    FILE *f=fopen(statefile,"rb");if(!f)return 0;
    size_t n=fread(header,1,sizeof header,f);fclose(f);
    if(n>=QSTATE_HEADER&&!memcmp(header,state_magic,8)&&!memcmp(header+8,ROM_SHA1,40))memcpy(hash,header+48,40);
    else if(n>=RA_STATE_HEADER&&!memcmp(header,ra_state_magic,8)&&!memcmp(header+8,ROM_SHA1,40)&&ra_casual_states()&&!memcmp(header+48,ra_session_account,40))memcpy(hash,header+96,40);
    else return 0;
    int k=snprintf(path,1240,"%s.thumb",statefile);return k>0&&k<1240;
}
static int thumb_write(const char *dir,int slot){
    char p[1240],hash[40];
    if(!thumb_path(dir,slot,p,hash))return 0;
    uint8_t data[THUMB_HEADER+THUMB_W*THUMB_H*3];
    memcpy(data,"FE4THM01",8);memcpy(data+8,hash,40);
    for(int y=0;y<THUMB_H;y++)for(int x=0;x<THUMB_W;x++){
        uint32_t v=wideBuf[(y*DISPLAY_H/THUMB_H)*DISPLAY_W+x*DISPLAY_W/THUMB_W];size_t i=THUMB_HEADER+(y*THUMB_W+x)*3;
        data[i]=v>>16;data[i+1]=v>>8;data[i+2]=v;
    }
    if(!write_atomic(p,data,sizeof data)){remove(p);return 0;}return 1;
}
static int thumb_read(const char *dir,int slot,uint32_t pixels[THUMB_W*THUMB_H]){
    char p[1240],hash[40];
    if(!thumb_path(dir,slot,p,hash))return 0;
    uint8_t d[THUMB_HEADER+THUMB_W*THUMB_H*3];FILE *f=fopen(p,"rb");if(!f)return 0;
    int ok=fread(d,1,sizeof d,f)==sizeof d&&fgetc(f)==EOF&&!ferror(f);fclose(f);
    if(!ok||memcmp(d,"FE4THM01",8)||memcmp(d+8,hash,40))return 0;
    for(int i=0;i<THUMB_W*THUMB_H;i++){const uint8_t *v=d+THUMB_HEADER+3*i;pixels[i]=0xff000000u|((uint32_t)v[0]<<16)|((uint32_t)v[1]<<8)|v[2];}
    return 1;
}
static int state_io(Snes *s,const char *dir,int slot,int saving) {
    int ok=state_io_inner(s,dir,slot,saving);
    if(ok&&saving){thumb_write(dir,slot);thumb_revision++;}
    return ok;
}
/* An imported offline save never touches the RA account-specific storage.
 * Preserve a separate backup; don't silently overwrite an earlier backup. */
static int import_battery(Snes *s,uint8_t data[APP_SAVE_BYTES]){
    if(ra_locked()||ra_active||withdrawal.stage)return 0;
    uint8_t previous[APP_SAVE_BYTES];
    if(snes_saveBattery(s,NULL)!=APP_SAVE_BYTES||snes_saveBattery(s,previous)!=APP_SAVE_BYTES)return 0;
    char path[1200];int found=0;
    for(int i=1;i<=999;i++){
        if(snprintf(path,sizeof path,"%s.before-import-%03d",savepath,i)>=(int)sizeof path)return 0;
        FILE *f=fopen(path,"rb");if(f){fclose(f);continue;}if(errno!=ENOENT)return 0;
        found=1;break;
    }
    if(!found||!write_atomic(path,previous,sizeof previous))return 0;
    if(!snes_loadBattery(s,data,APP_SAVE_BYTES))return 0;
    if(!write_atomic(savepath,data,APP_SAVE_BYTES)){snes_loadBattery(s,previous,APP_SAVE_BYTES);return 0;}
    snes_reset(s,true);snes_loadBattery(s,data,APP_SAVE_BYTES);mode_update_hook();fe4wide_attach(s,wideBuf);
    return 1;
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
/* Separate preferences keep the old save and config formats unchanged. */
static int screen_fit_path(char *path,size_t n) {
    int len=snprintf(path,n,"%s.screenfit",configpath);return len>0&&(size_t)len<n;
}
static void load_screen_fit(void) {
    screen_fit_setting=FIT_ORIGINAL;
    char path[1240],line[32];
    if(!screen_fit_path(path,sizeof path))return;
    FILE *f=fopen(path,"rb");if(!f)return;
    int migrate=0;
    if(fgets(line,sizeof line,f)&&fgetc(f)==EOF) {
        for(int i=0;i<FIT_COUNT;i++)if(!strcmp(line,fit_codes[i]))screen_fit_setting=i;
        /* Existing installs that used the removed stretching mode keep
         * adaptive centering, now always at the original proportions. */
        if(!strcmp(line,"fullscreen\n")){screen_fit_setting=FIT_ADAPTIVE;migrate=1;}
    }
    fclose(f);
    if(migrate)write_atomic(path,fit_codes[FIT_ADAPTIVE],strlen(fit_codes[FIT_ADAPTIVE]));
}
static int save_screen_fit(int value) {
    char path[1240];if(value<0||value>=FIT_COUNT||!screen_fit_path(path,sizeof path))return 0;
    return write_atomic(path,fit_codes[value],strlen(fit_codes[value]));
}
/* Video timing preferences are separate from campaign/save formats. */
static int video_sync_path(char *path,size_t size) {
    int n=snprintf(path,size,"%s.videosync",configpath);return n>0&&(size_t)n<size;
}
static void load_video_sync(void) {
    vsync_setting=1;
    char path[1240],line[24];
    if(!video_sync_path(path,sizeof path))return;
    FILE *f=fopen(path,"rb");if(!f)return;
    if(fgets(line,sizeof line,f)&&fgetc(f)==EOF){
        if(!strcmp(line,"VSYNC1 OFF\n"))vsync_setting=0;
        else if(!strcmp(line,"VSYNC1 ON\n"))vsync_setting=1;
    }
    fclose(f);
}
static int save_video_sync(int value) {
    char path[1240];
    if(value<0||value>1||!video_sync_path(path,sizeof path))return 0;
    const char *data=value?"VSYNC1 ON\n":"VSYNC1 OFF\n";
    return write_atomic(path,data,strlen(data));
}
static int extras_path(char path[1240]) {
    int k=snprintf(path,1240,"%s.extras",configpath);return k>0&&k<1240;
}
static int save_extras(void) {
    char path[1240],data[80];
    int k=snprintf(data,sizeof data,"EXTRAS1 %d %d %d %d %d\n",crt_intensity,touch_mode,touch_size,touch_opacity,vibration);
    return extras_path(path)&&k>0&&k<(int)sizeof data&&write_atomic(path,data,k);
}
static void load_extras(void) {
    char path[1240],tag[16],extra;int a,b,c,d,e;
    if(!extras_path(path))return;
    FILE *f=fopen(path,"r");if(!f)return;
    int ok=fscanf(f,"%15s%d%d%d%d%d %c",tag,&a,&b,&c,&d,&e,&extra)==6;
    fclose(f);
    if(ok&&!strcmp(tag,"EXTRAS1")&&a>=0&&a<=150&&a%25==0&&b>=0&&b<=2&&c>=75&&c<=125&&c%25==0&&d>=25&&d<=100&&d%25==0&&(e==0||e==1)){
        crt_intensity=a;touch_mode=b;touch_size=c;touch_opacity=d;vibration=e;
    }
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
static void text5_alpha(SDL_Renderer *r, int x, int y, int scale, const char *str, Uint8 red, Uint8 green, Uint8 blue,Uint8 alpha) {
    SDL_SetRenderDrawColor(r, red, green, blue, alpha);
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
static void text5(SDL_Renderer *r,int x,int y,int scale,const char *str,Uint8 red,Uint8 green,Uint8 blue){
    text5_alpha(r,x,y,scale,str,red,green,blue,255);
}
enum { M_RESUME, M_SLOT, M_SAVE, M_LOAD, M_SPEED, M_AUTO, M_DISPLAY, M_DIFFICULTY, M_DEATH, M_ASSIST,
       M_HEAL, M_GOLD, M_EXP, M_VOLUME, M_MUTE, M_FAST_AUDIO, M_RESET_CONTROLS, M_EXPORT, M_IMPORT, M_EXIT, M_COUNT };
enum { UI_ROOT, UI_CAMPAIGN, UI_SAVES, UI_DISPLAY, UI_GAMEPLAY, UI_ASSISTS,
       UI_AUDIO, UI_CONTROLS, UI_ACHIEVEMENTS, UI_DIFFICULTY, UI_DEATH, UI_BINDING, UI_RA_LIST, UI_SCREEN_FIT, UI_EXTRAS, UI_CRT, UI_VIDEO_SYNC, UI_OPTIONS, UI_FILTERS };
enum { ROOT_PLAY, ROOT_CAMPAIGN, ROOT_SAVES, ROOT_OPTIONS, ROOT_RA, ROOT_EXIT, UI_ROOT_COUNT };
enum { OPT_GAMEPLAY, OPT_ASSISTS, OPT_AUDIO, OPT_DISPLAY, OPT_FILTERS, OPT_CONTROLS, OPT_COUNT };
enum { DISPLAY_SCREEN_FIT, DISPLAY_VIDEO_SYNC, DISPLAY_MENU_COUNT };
enum { ACT_NONE, ACT_UP, ACT_DOWN, ACT_LEFT, ACT_RIGHT, ACT_OK, ACT_BACK, ACT_MENU };
typedef struct {
    int open, selected, confirm, block_buttons, filters_menu, preview, startup;
    int page, root_selected, choice, flash_row, last_action, control_row, ra_row, ra_index;
    int extra_row, document_pending, option_selected, display_selected, exit_requested;
    Uint32 flash, last_action_tick;
    char notice[64];
    Uint32 until;
    RaUnlock unlock;
    Uint32 unlock_until;
} Overlay;
typedef struct { SDL_TouchID device; SDL_FingerID finger; unsigned bits; int active; } TouchSlot;
static TouchSlot touches[16];
#define TOUCH_MENU (1u<<12)
#define TOUCH_FAST (1u<<13)
static void touch_clear(void){memset(touches,0,sizeof touches);}
static unsigned touch_mask(void) {
    unsigned b=0;for(int i=0;i<16;i++)if(touches[i].active)b|=touches[i].bits;return b;
}
static int touch_game_visible(SDL_GameController *pad){return touch_mode==1||(touch_mode==0&&!pad);}
static int touch_menu_visible(SDL_GameController *pad){return touch_mode==1||!pad;}
typedef struct {int x,y,w,h;unsigned bits;const char *label;} TouchButton;
static int touch_buttons(TouchButton *b) {
    int sz=24*touch_size/100, d=sz+3;
    TouchButton v[]={
        {43-sz/2,166-d-sz/2,sz,sz,1u<<4,"UP"},
        {43-sz/2,166+d-sz/2,sz,sz,1u<<5,"DN"},
        {43-d-sz/2,166-sz/2,sz,sz,1u<<6,"LT"},
        {43+d-sz/2,166-sz/2,sz,sz,1u<<7,"RT"},
        {354-sz/2,166-d-sz/2,sz,sz,1u<<9,"X"},
        {354-sz/2,166+d-sz/2,sz,sz,1u<<0,"B"},
        {354-d-sz/2,166-sz/2,sz,sz,1u<<1,"Y"},
        {354+d-sz/2,166-sz/2,sz,sz,1u<<8,"A"},
        {5,7,43,20,1u<<10,"L"},{352,7,43,20,1u<<11,"R"},
        {123,197,45,21,1u<<2,"SEL"},{232,197,45,21,1u<<3,"START"},
        {177,197,46,21,TOUCH_MENU,"MENU"},{177,7,46,21,TOUCH_FAST,"FF"}
    };
    memcpy(b,v,sizeof v);return sizeof v/sizeof v[0];
}
static int touch_contains(const TouchButton *b,int x,int y) {
    return x>=b->x&&y>=b->y&&x<b->x+b->w&&y<b->y+b->h;
}
static const TouchButton touch_nav[]={
    {5,200,62,24,ACT_UP,"UP"},{70,200,62,24,ACT_DOWN,"DOWN"},
    {135,200,62,24,ACT_LEFT,"LEFT"},{200,200,62,24,ACT_RIGHT,"RIGHT"},
    {265,200,62,24,ACT_OK,"OK"},{330,200,65,24,ACT_BACK,"BACK"}
};
/* SDL logical rendering normalizes touch events to the logical viewport. */
static int touch_event(const SDL_Event *e,Overlay *m,SDL_GameController *pad) {
    if(e->type!=SDL_FINGERDOWN&&e->type!=SDL_FINGERMOTION&&e->type!=SDL_FINGERUP)return ACT_NONE;
    int idx=-1,free_slot=-1;
    for(int i=0;i<16;i++){
        if(touches[i].active&&touches[i].finger==e->tfinger.fingerId&&touches[i].device==e->tfinger.touchId)idx=i;
        if(!touches[i].active&&free_slot<0)free_slot=i;
    }
    if(e->type==SDL_FINGERUP){if(idx>=0)touches[idx].active=0;return ACT_NONE;}
    if(!(e->tfinger.x>=0&&e->tfinger.x<1&&e->tfinger.y>=0&&e->tfinger.y<1)){
        if(idx>=0)touches[idx].bits=0;return ACT_NONE;
    }
    int x=(int)(e->tfinger.x*DISPLAY_W),y=(int)(e->tfinger.y*DISPLAY_H);
    if(m->open) {
        if(idx>=0)touches[idx].active=0;
        if(!touch_menu_visible(pad)||e->type!=SDL_FINGERDOWN)return ACT_NONE;
        for(int i=0;i<6;i++)if(touch_contains(&touch_nav[i],x,y))return touch_nav[i].bits;
        return ACT_NONE;
    }
    if(!touch_game_visible(pad))return ACT_NONE;
    if(idx<0){if(e->type!=SDL_FINGERDOWN||free_slot<0)return ACT_NONE;idx=free_slot;}
    unsigned old=touches[idx].active?touches[idx].bits:0;
    unsigned bits=0;TouchButton b[14];int n=touch_buttons(b);
    for(int i=0;i<n;i++)if(touch_contains(&b[i],x,y)){bits=b[i].bits;break;}
    touches[idx]=(TouchSlot){e->tfinger.touchId,e->tfinger.fingerId,bits,1};
    if((bits&TOUCH_MENU)&&!(old&TOUCH_MENU)){touch_clear();return ACT_MENU;}
    return ACT_NONE;
}
static void draw_touch(SDL_Renderer *r,Overlay *m,SDL_GameController *pad) {
    SDL_SetRenderDrawBlendMode(r,SDL_BLENDMODE_BLEND);
    if(m->open&&touch_menu_visible(pad)){
        fill(r,0,200,400,24,10,24,48,255);
        for(int i=0;i<6;i++){
            const TouchButton *b=&touch_nav[i];fill(r,b->x,b->y+2,b->w,b->h-4,42,75,121,255);
            text5(r,b->x+(b->w-(int)strlen(b->label)*6)/2,b->y+8,1,b->label,245,234,208);
        }
    } else if(!m->open&&touch_game_visible(pad)){
        TouchButton b[14];int n=touch_buttons(b);unsigned mask=touch_mask();
        for(int i=0;i<n;i++){
            int a=mask&b[i].bits?230:touch_opacity*255/100;
            fill(r,b[i].x,b[i].y,b[i].w,b[i].h,12,32,58,a);
            fill(r,b[i].x,b[i].y,b[i].w,1,225,194,125,a);
            /* glyphs are drawn as native frontend labels */
            text5_alpha(r,b[i].x+(b[i].w-(int)strlen(b[i].label)*6)/2,b[i].y+(b[i].h-7)/2,1,b[i].label,245,234,208,a);
        }
    }
    SDL_SetRenderDrawBlendMode(r,SDL_BLENDMODE_NONE);
}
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
static const int save_rows[]={M_SLOT,M_SAVE,M_LOAD,M_EXPORT,M_IMPORT};
static const int gameplay_rows[]={M_SPEED,M_AUTO};
static const int assist_rows[]={M_ASSIST,M_HEAL,M_GOLD,M_EXP};
static const int audio_rows[]={M_VOLUME,M_MUTE,M_FAST_AUDIO};
static const char *const root_labels[UI_ROOT_COUNT]={
    "RESUME GAME","CAMPAIGN","SAVE & LOAD","OPTIONS","RETROACHIEVEMENTS","EXIT"
};
static const int root_pages[UI_ROOT_COUNT]={
    UI_ROOT,UI_CAMPAIGN,UI_SAVES,UI_OPTIONS,UI_ACHIEVEMENTS,UI_ROOT
};
static const char *const option_labels[OPT_COUNT]={
    "GAMEPLAY","ASSISTS","AUDIO","DISPLAY","FILTERS","CONTROLS"
};
static const int option_pages[OPT_COUNT]={
    UI_GAMEPLAY,UI_ASSISTS,UI_AUDIO,UI_DISPLAY,UI_FILTERS,UI_CONTROLS
};
static const char *const display_menu_labels[DISPLAY_MENU_COUNT]={"SCREEN FIT","VIDEO SYNC"};
static const int display_menu_pages[DISPLAY_MENU_COUNT]={UI_SCREEN_FIT,UI_VIDEO_SYNC};
static const int *page_rows(int page,int *count) {
    switch(page) {
    case UI_CAMPAIGN: *count=2; return campaign_rows;
    case UI_SAVES: *count=5; return save_rows;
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
    touch_clear();m->open=open; m->confirm=0; m->filters_menu=0;
    m->page=UI_ROOT; m->root_selected=ROOT_PLAY; m->option_selected=OPT_GAMEPLAY; m->display_selected=DISPLAY_SCREEN_FIT; m->selected=M_RESUME; m->flash=0;
    if(!open)m->block_buttons=1;
    if(audio) {SDL_ClearQueuedAudio(audio); SDL_PauseAudioDevice(audio,open);}
}
static void enter_page(Overlay *m,int page) {
    m->page=page; m->filters_menu=page==UI_FILTERS;
    m->confirm=0; m->flash=0; m->notice[0]=0;
    int count;
    const int *rows=page_rows(page,&count);
    if(count)m->selected=rows[0];
    if(page==UI_FILTERS)m->preview=display_setting;
    if(page==UI_OPTIONS)m->option_selected=OPT_GAMEPLAY;
    if(page==UI_DISPLAY)m->display_selected=DISPLAY_SCREEN_FIT;
    if(page==UI_SCREEN_FIT)m->choice=screen_fit_setting;
    if(page==UI_VIDEO_SYNC)m->choice=vsync_setting;
    if(page==UI_EXTRAS)m->extra_row=0;
    if(page==UI_DIFFICULTY)m->choice=difficulty_setting;
    if(page==UI_DEATH)m->choice=casual_setting;
    if(page==UI_CONTROLS)m->control_row=0;
    if(page==UI_ACHIEVEMENTS)m->ra_row=0;
    if(page==UI_RA_LIST)m->ra_index=0;
    if(page==UI_BINDING)m->choice=bind_index(pad_bindings[custom_actions[m->control_row]]);
}
static void back_page(Overlay *m) {
    int previous=m->page;
    if(previous==UI_DIFFICULTY || previous==UI_DEATH) {
        enter_page(m,UI_CAMPAIGN);
        m->selected=previous==UI_DIFFICULTY?M_DIFFICULTY:M_DEATH;
    } else if(previous==UI_EXTRAS) {
        enter_page(m,UI_CONTROLS);m->control_row=CUSTOM_COUNT+2;
    } else if(previous==UI_VIDEO_SYNC) {
        enter_page(m,UI_DISPLAY);m->display_selected=DISPLAY_VIDEO_SYNC;
    } else if(previous==UI_CRT) {
        enter_page(m,UI_FILTERS);m->preview=DISPLAY_COUNT;
    } else if(previous==UI_SCREEN_FIT) {
        enter_page(m,UI_DISPLAY);m->display_selected=DISPLAY_SCREEN_FIT;
    } else if(previous==UI_RA_LIST) {
        enter_page(m,UI_ACHIEVEMENTS);m->ra_row=2;
    } else if(previous==UI_BINDING) {
        int control_row=m->control_row;
        enter_page(m,UI_CONTROLS);m->control_row=control_row;
    } else {
        for(int i=0;i<OPT_COUNT;i++)if(previous==option_pages[i]){
            enter_page(m,UI_OPTIONS);m->option_selected=i;return;
        }
        enter_page(m,UI_ROOT);
        for(int i=ROOT_CAMPAIGN;i<ROOT_EXIT;i++)if(previous==root_pages[i])m->root_selected=i;
    }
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
    if(!ra_original_rom || !ra_rules_ok() || !ra_mode_valid() || !ra_user()[0] ||
       !s->cart || !s->cart->rom || s->cart->romSize!=ROM_BYTES ||
       snes_saveBattery(s,NULL)!=8192) return 0;
    char account[41],path[sizeof savepath];
    const char *user=ra_user();
    sha1((const uint8_t*)user,strlen(user),account);
    if(snprintf(path,sizeof path,ra_mode()==RA_MODE_HARDCORE?"%s/ra-hardcore-%s.srm":"%s/ra-%s.srm",dir,account)>=(int)sizeof path)return 0;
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
    memcpy(ra_session_account,account,sizeof account);
    if(slot_setting>MANUAL_SLOTS)slot_setting=1;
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
    if((ra_locked()&&m->selected==M_ASSIST)||(!states_allowed()&&m->selected==M_AUTO)){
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
    case M_SLOT: {int count=ra_casual_states()?MANUAL_SLOTS+1:SLOT_COUNT;slot_setting=(slot_setting+delta+count)%count;break;}
    case M_SPEED: speed_setting=2+(speed_setting-2+delta+3)%3;break;
    case M_AUTO: auto_setting=!auto_setting;break;
    case M_ASSIST: assist_setting=!assist_setting;break;
    default:return;
    }
    if(save_config()) flash_row(m,m->selected);
    else notify(m,"CONFIG SAVE FAILED");
}
static int handle_menu(Overlay *m,int a,Snes *s,const char *dir,SDL_AudioDeviceID audio) {
    if(!a||m->exit_requested)return 0;
    if(m->document_pending){notify(m,"FINISH DOCUMENT PICKER");return 0;}
    /* Guard controllers that report the same physical press twice. */
    Uint32 now=SDL_GetTicks();
    if(a==m->last_action && (Uint32)(now-m->last_action_tick)<100)return 0;
    m->last_action=a; m->last_action_tick=now;
    if(!m->open) {if(a==ACT_MENU)set_menu(m,1,audio);return 0;}
    if(m->filters_menu) {
        if(a==ACT_BACK || a==ACT_MENU) {back_page(m);return 0;}
        if(a==ACT_UP || a==ACT_LEFT) {m->preview=(m->preview+DISPLAY_COUNT)%(DISPLAY_COUNT+1);m->flash=0;}
        if(a==ACT_DOWN || a==ACT_RIGHT) {m->preview=(m->preview+1)%(DISPLAY_COUNT+1);m->flash=0;}
        if(a==ACT_OK) {
            if(m->preview==DISPLAY_COUNT){enter_page(m,UI_CRT);return 0;}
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
        if(row==M_EXIT){m->exit_requested=1;touch_clear();return 0;}
        if((ra_locked()&&(row==M_DEATH||(row>=M_HEAL&&row<=M_EXP)))||(!states_allowed()&&(row==M_LOAD||row==M_SAVE))){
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
            notify(m,state_failure);
        } else if(row==M_IMPORT) {
            if(!m->startup||ra_locked()||ra_active){notify(m,"OFFLINE SETUP ONLY");return 0;}
            if(app_document_start(1,NULL))m->document_pending=1;
            else notify(m,"DOCUMENT PICKER UNAVAILABLE");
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
            if(m->root_selected==ROOT_PLAY) {if(a==ACT_OK)resume_game(m,s,dir,audio);}
            else if(m->root_selected==ROOT_EXIT) {if(a==ACT_OK)m->confirm=M_EXIT+1;}
            else enter_page(m,root_pages[m->root_selected]);
        }
        return 0;
    }
    if(m->page==UI_OPTIONS) {
        if(a==ACT_UP||a==ACT_DOWN)m->option_selected=(m->option_selected+OPT_COUNT+(a==ACT_UP?-1:1))%OPT_COUNT;
        if(a==ACT_OK||a==ACT_RIGHT)enter_page(m,option_pages[m->option_selected]);
        return 0;
    }
    if(m->page==UI_DISPLAY) {
        if(a==ACT_UP||a==ACT_DOWN)m->display_selected=(m->display_selected+DISPLAY_MENU_COUNT+(a==ACT_UP?-1:1))%DISPLAY_MENU_COUNT;
        if(a==ACT_OK||a==ACT_RIGHT)enter_page(m,display_menu_pages[m->display_selected]);
        return 0;
    }
    if(m->page==UI_CRT) {
        int old=crt_intensity;
        if(a==ACT_LEFT||a==ACT_DOWN)crt_intensity=mode_clamp(crt_intensity-25,0,150);
        if(a==ACT_RIGHT||a==ACT_UP)crt_intensity=mode_clamp(crt_intensity+25,0,150);
        if(a==ACT_OK)crt_intensity=100;
        if(old!=crt_intensity){if(!save_extras()){crt_intensity=old;notify(m,"CONFIG SAVE FAILED");}else flash_row(m,0);}
        return 0;
    }
    if(m->page==UI_EXTRAS) {
        if(a==ACT_UP||a==ACT_DOWN){m->extra_row=(m->extra_row+4+(a==ACT_UP?-1:1))%4;return 0;}
        if(a==ACT_OK||a==ACT_LEFT||a==ACT_RIGHT){
            int *val=m->extra_row==0?&touch_mode:m->extra_row==1?&touch_size:m->extra_row==2?&touch_opacity:&vibration;
            int old=*val,delta=a==ACT_LEFT?-1:1;
            if(m->extra_row==0)*val=(*val+3+delta)%3;
            else if(m->extra_row==1)*val=mode_clamp(*val+25*delta,75,125);
            else if(m->extra_row==2)*val=mode_clamp(*val+25*delta,25,100);
            else *val=!*val;
            if(!save_extras()){*val=old;notify(m,"CONFIG SAVE FAILED");}else flash_row(m,m->extra_row);
        }
        return 0;
    }
    if(m->page==UI_VIDEO_SYNC) {
        if(a==ACT_UP||a==ACT_DOWN||a==ACT_LEFT||a==ACT_RIGHT){m->choice=1-m->choice;m->flash=0;}
        if(a==ACT_OK){
            if(save_video_sync(m->choice)){vsync_setting=m->choice;vsync_pending=1;flash_row(m,m->choice);}
            else notify(m,"CONFIG SAVE FAILED");
        }
        return 0;
    }
    if(m->page==UI_SCREEN_FIT) {
        if(a==ACT_UP||a==ACT_LEFT){m->choice=(m->choice+FIT_COUNT-1)%FIT_COUNT;m->flash=0;}
        if(a==ACT_DOWN||a==ACT_RIGHT){m->choice=(m->choice+1)%FIT_COUNT;m->flash=0;}
        if(a==ACT_OK) {
            if(save_screen_fit(m->choice)){screen_fit_setting=m->choice;flash_row(m,m->choice);}
            else notify(m,"CONFIG SAVE FAILED");
        }
        return 0;
    }
    if(m->page==UI_RA_LIST){
        int count=ra_list_count();
        if(ra_state()!=RA_READY){back_page(m);return 0;}
        if(count>0){
            int delta=a==ACT_UP?-1:a==ACT_DOWN?1:a==ACT_LEFT?-5:a==ACT_RIGHT?5:0;
            m->ra_index+=delta;
            if(m->ra_index<0)m->ra_index=0;
            if(m->ra_index>=count)m->ra_index=count-1;
        }
        if(a==ACT_OK){if(!ra_list_refresh())notify(m,"CANNOT REFRESH ACHIEVEMENTS");if(m->ra_index>=ra_list_count())m->ra_index=0;}
        return 0;
    }
    if(m->page==UI_ACHIEVEMENTS) {
        if(a==ACT_UP||a==ACT_DOWN){m->ra_row=(m->ra_row+4+(a==ACT_UP?-1:1))%4;m->flash=0;return 0;}
        if(a==ACT_OK||((a==ACT_LEFT||a==ACT_RIGHT)&&m->ra_row==0)){
            if(m->ra_row==3){
                if(ra_state()==RA_LOGIN_DIALOG||ra_state()==RA_SIGNING_IN||ra_state()==RA_LOADING){notify(m,"CANCEL SIGN IN FIRST");return 0;}
                ra_forget_login();notify(m,"SAVED LOGIN CLEARED");return 0;
            }
            if(m->ra_row==2){
                if(ra_state()==RA_READY&&ra_list_refresh())enter_page(m,UI_RA_LIST);
                else notify(m,"SIGN IN TO VIEW ACHIEVEMENTS");
                return 0;
            }
            if(ra_active||!m->startup){notify(m,"RESTART APP TO CHANGE RA SESSION");return 0;}
            if(ra_state()==RA_UNAVAILABLE){notify(m,"RA UNAVAILABLE");return 0;}
            if(m->ra_row==0){
                if(ra_locked()){notify(m,"DISCONNECT BEFORE CHANGING MODE");return 0;}
                int next=ra_mode()==RA_MODE_CASUAL?RA_MODE_HARDCORE:RA_MODE_CASUAL;
                if(next==RA_MODE_HARDCORE&&!ra_hardcore_available()){notify(m,"HARDCORE AWAITING RA APPROVAL");return 0;}
                if(ra_select_mode(next))flash_row(m,0);
                else notify(m,"CANNOT CHANGE RA MODE");
                return 0;
            }
            if(ra_locked()){ra_disconnect();return 0;}
            if(!ra_rules_ok()){notify(m,"REQUIRE NORMAL / CLASSIC / ASSISTS OFF");return 0;}
            ra_login();
        }
        return 0;
    }
    if(m->page==UI_CONTROLS) {
        int count=CUSTOM_COUNT+3;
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
            } else if(m->control_row==CUSTOM_COUNT+2){if(a!=ACT_LEFT)enter_page(m,UI_EXTRAS);}
            else if(a==ACT_OK)m->confirm=M_RESET_CONTROLS+1;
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
    if((ra_locked()&&(m->selected==M_ASSIST||(m->selected>=M_HEAL&&m->selected<=M_EXP)))||(!states_allowed()&&(m->selected==M_SAVE||m->selected==M_LOAD||m->selected==M_AUTO))){
        notify(m,"LOCKED FOR RA SESSION");return 0;
    }
    if(m->selected==M_DIFFICULTY || m->selected==M_DEATH) {
        enter_page(m,m->selected==M_DIFFICULTY?UI_DIFFICULTY:UI_DEATH);
    } else if(m->selected==M_SLOT || m->selected==M_SPEED || m->selected==M_AUTO || m->selected==M_ASSIST || m->selected==M_VOLUME || m->selected==M_MUTE || m->selected==M_FAST_AUDIO) {
        option_adjust(m,1);
    } else if(m->selected==M_EXPORT||m->selected==M_IMPORT) {
        if(ra_locked()||ra_active||(m->selected==M_IMPORT&&!m->startup)){notify(m,"OFFLINE SETUP REQUIRED FOR IMPORT");return 0;}
        if(m->selected==M_IMPORT){m->confirm=M_IMPORT+1;return 0;}
        uint8_t data[APP_SAVE_BYTES];
        if(withdrawal.stage||snes_saveBattery(s,NULL)!=APP_SAVE_BYTES||snes_saveBattery(s,data)!=APP_SAVE_BYTES){notify(m,"SAVE NOT AVAILABLE");return 0;}
        if(app_document_start(0,data))m->document_pending=1;
        else notify(m,"DOCUMENT PICKER UNAVAILABLE");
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
    case UI_OPTIONS:return "OPTIONS";
    case UI_FILTERS:return "FILTERS";
    case UI_SCREEN_FIT:return "SCREEN FIT";
    case UI_EXTRAS:return "TOUCH / VIBRATION";
    case UI_CRT:return "CRT INTENSITY";
    case UI_VIDEO_SYNC:return "VIDEO SYNC";
    case UI_GAMEPLAY:return "GAMEPLAY";
    case UI_ASSISTS:return "ASSISTS";
    case UI_AUDIO:return "AUDIO";
    case UI_CONTROLS:return "CONTROLS";
    case UI_ACHIEVEMENTS:return "ACHIEVEMENTS";
    case UI_RA_LIST:return "ACHIEVEMENT LIST";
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
/* Separate from ordinary notifications: multiple unlocks get their own
 * time on screen, without blocking emulation or obscuring the whole display. */
static void draw_ra_unlock(SDL_Renderer *r,Overlay *m) {
    Uint32 now=SDL_GetTicks();
    if(!m->unlock.title[0] || (Sint32)(m->unlock_until-now)<=0){
        m->unlock.title[0]=0;
        if(ra_take_unlock(&m->unlock))m->unlock_until=now+4500;
    }
    if(!m->unlock.title[0])return;
    const int x=108,y=5,w=286,h=52,tx=x+47;
    fill(r,x+2,y+3,w,h,0,0,0,145);
    navy(r,x,y,w,h);frame(r,x,y,w,h,1);
    fill(r,x+2,y+2,w-4,2,227,185,101,255);
    /* Original geometric trophy, not an external badge or game asset. */
    fill(r,x+9,y+8,32,32,16,31,52,255);
    frame(r,x+9,y+8,32,32,0);
    fill(r,x+17,y+14,16,12,230,189,105,255);
    fill(r,x+13,y+15,4,7,201,155,76,255);
    fill(r,x+33,y+15,4,7,201,155,76,255);
    fill(r,x+22,y+26,6,6,230,189,105,255);
    fill(r,x+18,y+32,14,3,230,189,105,255);
    text5(r,tx,y+7,1,"ACHIEVEMENT UNLOCKED",247,223,171);
    char a[37]={0},b[37]={0},points[40];
    const char *title=m->unlock.title;
    size_t n=strlen(title),cut=n<36?n:36;
    if(n>36){size_t at=cut;while(at>20&&title[at]!=' ')at--;if(title[at]==' ')cut=at;}
    memcpy(a,title,cut);
    title+=cut;while(*title==' ')title++;
    snprintf(b,sizeof b,"%.36s",title);
    if(strlen(title)>36){b[33]='.';b[34]='.';b[35]='.';}
    text5(r,tx,y+18,1,a,235,240,248);
    if(b[0])text5(r,tx,y+28,1,b,235,240,248);
    snprintf(points,sizeof points,"CASUAL  +%u PTS",m->unlock.points);
    text5(r,tx,y+40,1,points,175,206,238);
    int bar=(int)((uint64_t)(m->unlock_until-now)*(w-4)/4500);
    if(bar>w-4)bar=w-4;
    if(bar>0)fill(r,x+2,y+h-3,bar,1,225,185,101,255);
}
static SDL_Texture *thumb_texture;
static unsigned thumb_texture_revision;
static void thumb_release(void){
    if(thumb_texture)SDL_DestroyTexture(thumb_texture);
    thumb_texture=NULL;thumb_texture_revision++;
}
static void draw_thumbnail(SDL_Renderer *r,const char *dir,int slot) {
    static uint32_t pixels[THUMB_W*THUMB_H];static int last_slot=-1,valid;
    static unsigned rev,texture_rev;static char last_path[1200];
    char path[1200]={0};
    if(!state_path(dir,slot,path)){last_slot=-1;thumb_release();return;}
    if(last_slot!=slot||rev!=thumb_revision||texture_rev!=thumb_texture_revision||strcmp(path,last_path)){
        thumb_release();texture_rev=thumb_texture_revision;
        valid=thumb_read(dir,slot,pixels);last_slot=slot;rev=thumb_revision;snprintf(last_path,sizeof last_path,"%s",path);
        if(valid){
            thumb_texture=SDL_CreateTexture(r,SDL_PIXELFORMAT_ARGB8888,SDL_TEXTUREACCESS_STATIC,THUMB_W,THUMB_H);
            if(!thumb_texture||SDL_UpdateTexture(thumb_texture,NULL,pixels,THUMB_W*4)!=0){thumb_release();texture_rev=thumb_texture_revision;valid=0;}
        }
    }
    if(!valid){text5(r,264,128,1,"NO PREVIEW",162,181,210);return;}
    if(thumb_texture){SDL_Rect dst={264,115,116,65};SDL_RenderCopy(r,thumb_texture,NULL,&dst);}
}
static void draw_overlay(SDL_Renderer *r,Overlay *m,Snes *s,const char *dir,int speeding) {
    SDL_SetRenderDrawBlendMode(r,SDL_BLENDMODE_BLEND);
    if(m->open) {
        if(m->filters_menu) {
            /* Do not cover the existing fixed preview at (170,50,224,125). */
            navy(r,0,0,400,49);navy(r,0,49,169,128);
            navy(r,395,49,5,128);navy(r,0,177,400,47);
            frame(r,169,49,226,127,1);
            text5(r,12,10,2,"FILTERS",247,223,171);
            text5(r,250,15,1,"FILTER PREVIEW",162,181,210);
            fill(r,10,31,380,1,164,140,93,255);
            for(int i=0;i<DISPLAY_COUNT;i++) {
                int y=38+i*16;
                menu_row(r,m,8,y,153,15,display_names[i],i==m->preview,i==display_setting,0,i);
            }
            menu_row(r,m,8,134,153,15,"CRT INTENSITY >",m->preview==DISPLAY_COUNT,0,0,DISPLAY_COUNT);
            char intensity[24];snprintf(intensity,sizeof intensity,"INTENSITY: %d%%",crt_intensity);
            text5(r,12,164,1,intensity,162,181,210);
            text5(r,175,184,1,"ACTIVE:",162,181,210);
            text5(r,223,184,1,display_names[display_setting],247,223,171);
            text5(r,12,202,1,"D-PAD: PREVIEW  A: APPLY  B: BACK",190,205,225);
        } else if(m->page==UI_CRT) {
            navy(r,0,0,400,49);navy(r,0,49,169,128);navy(r,395,49,5,128);navy(r,0,177,400,47);
            frame(r,169,49,226,127,1);
            text5(r,12,10,2,"CRT INTENSITY",247,223,171);
            text5(r,250,15,1,"LIVE PREVIEW",162,181,210);
            fill(r,10,31,380,1,164,140,93,255);
            char label[20];snprintf(label,sizeof label,"%d%%",crt_intensity);
            text5(r,14,56,2,label,247,223,171);
            fill(r,14,80,140,8,30,51,84,255);
            fill(r,14,80,140*crt_intensity/150,8,198,162,91,255);
            text5(r,14,105,1,"0%: EFFECT OFF",162,181,210);
            text5(r,14,122,1,"100%: STANDARD",162,181,210);
            text5(r,14,139,1,"150%: STRONG",162,181,210);
            text5(r,15,188,1,"LEFT / RIGHT: CHANGE  A: RESET  B: BACK",190,205,225);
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
                    menu_row(r,m,15,43+i*24,175,21,label,i==m->root_selected,0,0,i);
                }
                fill(r,201,43,1,151,89,99,115,255);
                text5(r,214,46,1,"CURRENT SETTINGS",247,223,171);
                detail(r,214,61,"DIFFICULTY",difficulty_names[difficulty_setting]);
                detail(r,214,88,"PERMADEATH",casual_setting?"CASUAL BETA":"CLASSIC");
                detail(r,214,115,"FILTER",display_names[display_setting]);
                char speed[20];snprintf(speed,sizeof speed,"X%d / AUTO %s",speed_setting,(auto_setting&&states_allowed())?"ON":"OFF");
                detail(r,214,142,"FAST FORWARD",speed);
                char sound[24];
                if(mute_setting)strcpy(sound,"MUTED");else snprintf(sound,sizeof sound,"%d%%",volume_setting);
                detail(r,214,169,"AUDIO",sound);
                text5(r,15,202,1,m->startup?"D-PAD: SELECT  A: OPEN / START":"D-PAD: SELECT  A: OPEN  B/R3: RESUME",190,205,225);
            } else if(m->page==UI_OPTIONS) {
                for(int i=0;i<OPT_COUNT;i++)menu_row(r,m,15,43+i*24,175,21,option_labels[i],m->option_selected==i,0,0,i);
                fill(r,201,43,1,151,89,99,115,255);
                text5(r,214,46,1,"CURRENT SETTINGS",247,223,171);
                char speed[32],sound[24];
                snprintf(speed,sizeof speed,"X%d / AUTO %s",speed_setting,(auto_setting&&states_allowed())?"ON":"OFF");
                if(mute_setting)strcpy(sound,"MUTED");else snprintf(sound,sizeof sound,"%d%%",volume_setting);
                detail(r,214,61,"FAST FORWARD",speed);
                detail(r,214,88,"ASSISTS",assist_setting?"ON":"OFF");
                detail(r,214,115,"AUDIO",sound);
                detail(r,214,142,"SCREEN FIT",fit_names[screen_fit_setting]);
                detail(r,214,169,"FILTER",display_names[display_setting]);
                text5(r,15,202,1,"D-PAD: SELECT  A: OPEN  B: BACK",190,205,225);
            } else if(m->page==UI_DISPLAY) {
                for(int i=0;i<DISPLAY_MENU_COUNT;i++)menu_row(r,m,15,49+i*31,175,25,display_menu_labels[i],m->display_selected==i,0,0,i);
                fill(r,201,43,1,139,89,99,115,255);
                text5(r,214,51,1,"CURRENT SETTINGS",247,223,171);
                detail(r,214,75,"SCREEN FIT",fit_names[screen_fit_setting]);
                detail(r,214,112,"VIDEO SYNC",vsync_setting?"ON":"OFF");
                text5(r,15,202,1,"D-PAD: SELECT  A: OPEN  B: BACK",190,205,225);
            } else if(m->page==UI_EXTRAS) {
                char labels[4][32];
                snprintf(labels[0],32,"TOUCH: %s",touch_modes[touch_mode]);
                snprintf(labels[1],32,"SIZE: %d%%",touch_size);
                snprintf(labels[2],32,"OPACITY: %d%%",touch_opacity);
                snprintf(labels[3],32,"VIBRATION: %s",vibration?"ON":"OFF");
                for(int i=0;i<4;i++)menu_row(r,m,15,45+i*31,228,26,labels[i],m->extra_row==i,0,0,i);
                text5(r,264,51,1,"AUTO HIDES WITH",162,181,210);
                text5(r,264,65,1,"PHYSICAL PAD",162,181,210);
                text5(r,264,101,1,"ON-SCREEN INPUT",162,181,210);
                text5(r,264,115,1,"MULTI-TOUCH",162,181,210);
                text5(r,15,202,1,"LEFT / RIGHT: CHANGE  B: BACK",190,205,225);
            } else if(m->page==UI_VIDEO_SYNC) {
                for(int i=0;i<2;i++){
                    char label[32];snprintf(label,sizeof label,"VSYNC: %s",vsync_names[i]);
                    menu_row(r,m,15,49+i*31,175,25,label,m->choice==i,vsync_setting==i,0,i);
                }
                fill(r,201,43,1,139,89,99,115,255);
                text5(r,214,51,1,"DISPLAY SYNC",247,223,171);
                text5(r,214,70,1,vsync_effective<0?"DRIVER UNAVAILABLE":vsync_effective?"ACTIVE: ON":"ACTIVE: OFF",vsync_effective<0?247:162,vsync_effective<0?187:181,vsync_effective<0?134:210);
                text5(r,214,96,1,m->choice?"REDUCES SCREEN TEAR":"LOWER SYNC LATENCY",162,181,210);
                text5(r,214,114,1,"NATIVE GAME SPEED",162,181,210);
                text5(r,214,132,1,"IMPROVED FRAME PACING",162,181,210);
                text5(r,214,150,1,"GAME STATE UNCHANGED",162,181,210);
                text5(r,15,202,1,"D-PAD: SELECT  A: APPLY  B: BACK",190,205,225);
            } else if(m->page==UI_SCREEN_FIT) {
                for(int i=0;i<FIT_COUNT;i++)menu_row(r,m,15,49+i*31,175,25,fit_names[i],m->choice==i,screen_fit_setting==i,0,i);
                fill(r,201,43,1,139,89,99,115,255);
                text5(r,214,51,1,"MAP SIDE MARGINS ONLY",247,223,171);
                if(m->choice==FIT_ORIGINAL) {
                    text5(r,214,73,1,"UNCHANGED WIDESCREEN",162,181,210);
                    text5(r,214,89,1,"DEFAULT MODE",162,181,210);
                } else {
                    text5(r,214,73,1,"CENTERS VISIBLE AREA",162,181,210);
                    text5(r,214,89,1,"KEEPS PROPORTIONS",162,181,210);
                }
                text5(r,214,123,1,"NO SCENE CHANGES",162,181,210);
                text5(r,214,139,1,"RA: ORIGINAL OUTPUT",162,181,210);
                text5(r,15,202,1,"D-PAD: SELECT  A: APPLY  B: BACK",190,205,225);
            } else if(m->page==UI_ACHIEVEMENTS) {
                int rs=ra_state();
                text5(r,15,43,1,ra_status(),rs==RA_ERROR?255:190,rs==RA_ERROR?165:205,rs==RA_ERROR?151:225);
                char account[48],progress[48];
                snprintf(account,sizeof account,"USER: %.36s",ra_user());
                for(char *p=account;*p;p++)if((unsigned char)*p<32||(unsigned char)*p>126)*p='?';
                if(ra_user()[0])text5(r,15,55,1,account,190,205,225);
                ra_summary(progress,sizeof progress);
                if(progress[0])text5(r,15,67,1,progress,247,223,171);
                const char *label=ra_active?"SESSION ACTIVE":!m->startup?"RESTART APP TO SIGN IN":
                    rs==RA_UNAVAILABLE?"NOT AVAILABLE":ra_locked()?"CANCEL / DISCONNECT":"SIGN IN";
                menu_row(r,m,15,79,370,19,ra_mode()==RA_MODE_HARDCORE?"MODE: HARDCORE":"MODE: CASUAL",m->ra_row==0,0,ra_locked()||!m->startup||rs==RA_UNAVAILABLE,0);
                menu_row(r,m,15,101,370,19,label,m->ra_row==1,ra_active,!m->startup||rs==RA_UNAVAILABLE,1);
                menu_row(r,m,15,123,370,19,"VIEW ACHIEVEMENTS",m->ra_row==2,0,rs!=RA_READY,2);
                menu_row(r,m,15,145,370,19,"FORGET SAVED LOGIN",m->ra_row==3,0,0,3);
                text5(r,15,170,1,ra_hardcore_available()?"HARDCORE TEST BUILD - MOCK SERVER":"HARDCORE: AWAITING RA APPROVAL",247,187,134);
                text5(r,15,181,1,"NORMAL / CLASSIC / ASSISTS OFF REQUIRED",162,181,210);
                text5(r,15,192,1,"CASUAL: ORIGINAL ROM / SEPARATE SAVES",162,181,210);
                text5(r,15,202,1,"D-PAD: SELECT  A: OK  B: BACK",190,205,225);
            } else if(m->page==UI_RA_LIST){
                int count=ra_list_count();
                char pos[48];snprintf(pos,sizeof pos,"%d / %d",count?m->ra_index+1:0,count);
                text5(r,15,42,1,pos,190,205,225);
                if(!count)text5(r,15,65,1,"NO ACHIEVEMENTS LOADED",247,223,171);
                int first=(m->ra_index/5)*5;
                for(int i=0;i<5&&first+i<count;i++){
                    RaAchievement item;
                    if(!ra_list_entry(first+i,&item))break;
                    char line[61];
                    snprintf(line,sizeof line,"%c %.42s  %u PTS",item.pending?'~':item.unlocked?'+':item.unsupported?'?':'-',item.title,item.points);
                    menu_row(r,m,15,55+19*i,370,17,line,first+i==m->ra_index,0,0,first+i);
                }
                RaAchievement chosen;
                if(ra_list_entry(m->ra_index,&chosen)){
                    const char *status=chosen.pending?"SYNC PENDING":chosen.unlocked?"UNLOCKED":chosen.unsupported?"UNSUPPORTED":chosen.challenge?"CHALLENGE ACTIVE":"LOCKED";
                    text5(r,15,153,1,status,247,223,171);
                    if(chosen.progress[0])text5(r,190,153,1,chosen.progress,190,205,225);
                    const char *p=chosen.description;
                    for(int i=0;i<3&&*p;i++){
                        char line[61];size_t n=strlen(p);if(n>60){n=60;while(n>0&&p[n]!=' ')n--;if(!n)n=60;}
                        memcpy(line,p,n);line[n]=0;text5(r,15,165+10*i,1,line,190,205,225);p+=n;while(*p==' ')p++;
                    }
                }
                text5(r,15,202,1,"D-PAD: BROWSE  A: REFRESH  B: BACK",190,205,225);
            } else if(m->page==UI_CONTROLS) {
                for(int i=0;i<CUSTOM_COUNT+3;i++) {
                    char label[40];
                    if(i<CUSTOM_COUNT)snprintf(label,sizeof label,"%s: %s",custom_labels[i],bind_name(pad_bindings[custom_actions[i]]));
                    else if(i==CUSTOM_COUNT)snprintf(label,sizeof label,"LEFT STICK: %s",stick_setting?"ON":"OFF");
                    else if(i==CUSTOM_COUNT+1)strcpy(label,"RESTORE DEFAULTS");
                    else strcpy(label,"TOUCH / VIBRATION >");
                    menu_row(r,m,15,42+i*13,228,12,label,i==m->control_row,0,0,i);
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
                strcpy(labels[M_EXPORT],"EXPORT BATTERY SAVE");strcpy(labels[M_IMPORT],"IMPORT BATTERY SAVE");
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
                    int disabled=((row==M_EXPORT||row==M_IMPORT)&&(ra_locked()||ra_active||(row==M_IMPORT&&!m->startup)))||(row==M_SAVE&&(m->startup||!slot_setting||slot_setting>=RECOVERY_SLOT))||
                        (row>=M_HEAL&&row<=M_EXP&&(m->startup||!assist_setting||!player_map(s)))||
                        (!states_allowed()&&(row==M_SAVE||row==M_LOAD||row==M_AUTO))||
                        (ra_locked()&&(row==M_ASSIST||row==M_DIFFICULTY||row==M_DEATH||(row>=M_HEAL&&row<=M_EXP)));
                    menu_row(r,m,15,45+i*(m->page==UI_SAVES?28:32),228,m->page==UI_SAVES?24:27,labels[row],row==m->selected,0,disabled,row);
                }
                fill(r,254,43,1,141,89,99,115,255);
                if(m->page==UI_CAMPAIGN) {
                    text5(r,264,51,1,"DIFFICULTY AND",162,181,210);
                    text5(r,264,67,1,"PERMADEATH ARE",162,181,210);
                    text5(r,264,83,1,"INDEPENDENT",247,223,171);
                } else if(m->page==UI_SAVES) {
                    text5(r,264,51,1,ra_casual_states()?"RA CASUAL STATES":"QUICK STATES",247,223,171);
                    text5(r,264,75,1,"MANUAL SLOTS 1-3",162,181,210);
                    if(ra_casual_states()){
                        text5(r,264,91,1,"ACCOUNT SPECIFIC",162,181,210);
                    }else{
                        text5(r,264,91,1,"SRM: OFFLINE ONLY",162,181,210);
                    }
                    draw_thumbnail(r,dir,slot_setting);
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
                    if(ra_locked()){
                        text5(r,264,75,1,"OFFLINE ONLY",247,187,134);
                        text5(r,264,91,1,"RA SAVE SEPARATE",162,181,210);
                        text5(r,264,107,1,"RESTART OFFLINE",162,181,210);
                    }else{
                        text5(r,264,75,1,"PLAYER MAP ONLY",162,181,210);
                        text5(r,264,91,1,"RECOVERY SAVED",162,181,210);
                        text5(r,264,107,1,"BEFORE APPLYING",162,181,210);
                    }
                }
                text5(r,15,202,1,"D-PAD: SELECT / CHANGE  A: OK  B: BACK",190,205,225);
            }
            if(m->confirm) {
                fill(r,0,0,400,224,0,0,0,140);
                navy(r,48,66,304,92);frame(r,48,66,304,92,1);
                int row=m->confirm-1;
                const char *q=row==M_EXIT?"EXIT GAME?":row==M_IMPORT?"IMPORT OFFLINE BATTERY SAVE?":row==M_RESET_CONTROLS?"RESTORE DEFAULT CONTROLS?":row==M_DEATH?"ENABLE EXPERIMENTAL CASUAL?":row==M_SAVE?"OVERWRITE THIS SLOT?":row==M_LOAD?"LOAD SELECTED STATE?":"APPLY ASSIST TO ALL UNITS?";
                text5(r,60,80,1,q,245,224,175);
                if(row==M_EXIT)text5(r,60,102,1,m->startup?"RETURN TO ANDROID":"UNSAVED PROGRESS WILL BE LOST",195,210,221);
                else if(row==M_IMPORT)text5(r,60,102,1,"CURRENT SAVE WILL BE BACKED UP",195,210,221);
                else if(row==M_RESET_CONTROLS)text5(r,60,102,1,"ONLY CONTROL BINDINGS RESET",195,210,221);
                else if(row==M_DEATH)text5(r,60,102,1,"CASUAL BACKUP WILL BE SAVED",195,210,221);
                else if(row>=M_HEAL&&row<=M_EXP)text5(r,60,102,1,"RECOVERY SLOT WILL HOLD BACKUP",195,210,221);
                else if(row==M_LOAD)text5(r,60,102,1,"UNSAVED PROGRESS WILL BE LOST",195,210,221);
                text5(r,60,138,1,"A: YES    B: CANCEL",222,232,240);
            }
        }
    }
    if(m->notice[0] && (Sint32)(m->until-SDL_GetTicks())>0) {
        int w=(int)strlen(m->notice)*6+14;if(w>390)w=390;
        int y=m->open?185:((m->unlock.title[0]&&(Sint32)(m->unlock_until-SDL_GetTicks())>0)?60:9);
        fill(r,(400-w)/2,y,w,13,8,14,24,245);
        text5(r,(400-w)/2+7,y+2,1,m->notice,244,223,170);
    } else if(speeding>1 && !m->open) {
        char label[12];snprintf(label,sizeof label,"X%d SPEED",speeding);
        fill(r,341,6,53,12,8,14,24,220);text5(r,345,8,1,label,244,223,170);
    }
    if(!m->open&&ra_active&&!m->unlock.title[0]){
        RaAchievement item;if(ra_indicator(&item)){
            fill(r,110,5,282,30,10,24,48,225);
            frame(r,110,5,282,30,0);
            char title[43];snprintf(title,sizeof title,"%.42s",item.title);
            text5(r,116,10,1,title,245,223,171);
            text5(r,116,22,1,item.progress,222,232,240);
        }
    }
    draw_ra_unlock(r,m);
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
/* A release build cannot use adb run-as. Validate a locally selected ROM
 * before replacing the private copy. No ROM is bundled or downloaded. */
static int read_rom_matching(const char *path, uint8_t *rom,const char *expected_hash) {
    FILE *f=fopen(path,"rb");
    if(!f)return 0;
    size_t n=fread(rom,1,ROM_BYTES,f);
    int extra=fgetc(f), good=n==ROM_BYTES && extra==EOF && !ferror(f);
    fclose(f);
    if(!good)return 0;
    char hash[41];sha1(rom,ROM_BYTES,hash);
    return !strcmp(hash,expected_hash);
}
static int read_supported_rom(const char *path,uint8_t *rom){
    return read_rom_matching(path,rom,ROM_SHA1);
}
/* Validate before atomic replacement; never touch the destination on a reject. */
static int promote_staged_rom(const char *staging,const char *rompath,uint8_t *rom,const char *expected_hash){
    return read_rom_matching(staging,rom,expected_hash)&&rename(staging,rompath)==0;
}
#ifdef __ANDROID__
static int import_rom_on_startup(const char *dir,const char *rompath,uint8_t *rom) {
    char staging[1024];
    int n=snprintf(staging,sizeof staging,"%s/fe4-naga.import",dir);
    if(n<0||n>=(int)sizeof staging)return 0;
    /* The Android picker writes only to the private staging file. */
    if(unlink(staging)!=0&&errno!=ENOENT)return 0;
    if(!app_rom_start())return 0;
    int status=0;
    while(!status){
        SDL_Event e;
        while(SDL_PollEvent(&e)){
            if(e.type==SDL_QUIT||e.type==SDL_APP_TERMINATING)return 0;
        }
        uint8_t ignored[APP_SAVE_BYTES];
        status=app_document_poll(ignored);
        if(!status)SDL_Delay(50);
    }
    if(status==1&&promote_staged_rom(staging,rompath,rom,ROM_SHA1))return 1;
    unlink(staging);
    return 0;
}
#endif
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
    load_screen_fit();
    load_extras();
    load_video_sync();
    rom=malloc(ROM_BYTES);
    if(!rom){error="Not enough memory to load ROM.";goto done;}
    if(!read_supported_rom(rompath,rom)){
#ifdef __ANDROID__
        if(!import_rom_on_startup(dir,rompath,rom)){
            error="ROM import canceled or invalid. Select your own supported 8 MiB headerless Project Naga ROM when reopening the app.";
            goto done;
        }
#else
        error="Expected the supported 8 MiB headerless Project Naga ROM.";goto done;
#endif
    }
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
    window = SDL_CreateWindow("FE4 Enhanced Edition - 0.9.7 alpha", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, FE4WIDE_W, 224, SDL_WINDOW_FULLSCREEN_DESKTOP);
    if (!window) { error = SDL_GetError(); goto done; }
    renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);
    if (!renderer) renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
    if (!renderer) { error = SDL_GetError(); goto done; }
    apply_video_sync(renderer);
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
    uint16_t vibration_previous=0;Uint32 vibration_last=0;
    unsigned shown_withdrawals=0;
    Overlay menu = {0};
    menu.startup=1; snes_runFrame(s); set_menu(&menu,1,audio);
    double carry = 0.0, autosave_time = 0.0;
    FramePacer pacer={0};
    int was_idle=1;
    Uint64 freq = SDL_GetPerformanceFrequency(), last = SDL_GetPerformanceCounter();
    while (running) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT || e.type == SDL_APP_TERMINATING) running = 0;
            if (e.type == SDL_APP_WILLENTERBACKGROUND || e.type == SDL_APP_DIDENTERBACKGROUND) {
                paused = 1;touch_clear();vibration_previous=0; if(!withdrawal.stage) save_battery(s);
                if (audio) { SDL_ClearQueuedAudio(audio); SDL_PauseAudioDevice(audio, 1); }
            }
            if (e.type == SDL_APP_DIDENTERFOREGROUND) {
                paused = 0; pacer_reset(&pacer); was_idle=1; carry = 0; last = SDL_GetPerformanceCounter();
                vsync_pending=1;
                display_release(&display_fx);thumb_release();display_failed=0;
                if (audio && !menu.open) SDL_PauseAudioDevice(audio, 0);
            }
            if (e.type == SDL_CONTROLLERDEVICEREMOVED && pad && !SDL_GameControllerGetAttached(pad)) {
                SDL_GameControllerClose(pad); pad = NULL;touch_clear();
            }
            if (e.type == SDL_CONTROLLERDEVICEADDED && !pad) {pad = open_pad();touch_clear();}
            if (!paused) {
                int action = menu_action(&e, pad);
                if(!action)action=touch_event(&e,&menu,pad);
                if (handle_menu(&menu, action, s, dir, audio)) {
                    pacer_reset(&pacer); was_idle=1; carry = 0; autosave_time = 0;
                    if (audio) SDL_ClearQueuedAudio(audio);
                }
                if(menu.exit_requested){running=0;break;}
            }
        }
        if (!running) break;
        ra_pump();
        if(menu.document_pending){
            uint8_t incoming[APP_SAVE_BYTES];int d=app_document_poll(incoming);
            if(d){
                menu.document_pending=0;
                if(d==2){
                    if(menu.startup&&!ra_locked()&&!ra_active&&import_battery(s,incoming)){notify(&menu,"SAVE IMPORTED - BACKUP CREATED");thumb_revision++;}
                    else notify(&menu,"IMPORT FAILED - ORIGINAL KEPT");
                }else notify(&menu,d==1?"BATTERY SAVE EXPORTED":d==3?"DOCUMENT CANCELED":"INVALID SAVE FILE OR I/O ERROR");
            }
        }
        const char *ra_msg=ra_notice();
        if(ra_msg)notify(&menu,ra_msg);
        Uint64 now = SDL_GetPerformanceCounter();
        double dt = (double)(now - last) / (double)freq; last = now;
        if (paused) { pacer_reset(&pacer); was_idle=1; SDL_Delay(20); continue; }
        if(vsync_pending){
            vsync_pending=0;
            if(!apply_video_sync(renderer) && menu.open)notify(&menu,"VSYNC UNAVAILABLE - SOFTWARE PACING");
            pacer_reset(&pacer);was_idle=1;last=SDL_GetPerformanceCounter();dt=0;
        }
        /* R3 or F1/Esc opens the menu, with L2+R2 as a handheld fallback. */
        int chord = pad && pad_input_down(pad, PAD_LT) && pad_input_down(pad, PAD_RT);
        if(chord && !trigger_chord) handle_menu(&menu,ACT_MENU,s,dir,audio);
        trigger_chord = chord;
        unsigned virtual_mask=touch_game_visible(pad)?touch_mask():0;
        uint16_t input = buttons(pad)|(virtual_mask&0xfff);
        if((input&0x30)==0x30)input&=~0x30;
        if((input&0xc0)==0xc0)input&=~0xc0;
        if(!menu.open&&!menu.block_buttons&&vibration&&(input&~vibration_previous)&&(Uint32)(SDL_GetTicks()-vibration_last)>=70){
            vibration_last=SDL_GetTicks();
            if(!pad||SDL_GameControllerRumble(pad,0x2000,0x2000,25)!=0)app_vibrate();
        }
        vibration_previous=input;
        if (menu.block_buttons && !input && !chord && !(pad && pad_input_down(pad,pad_bindings[PAD_FF]))) menu.block_buttons = 0;
        if (menu.open) {
            pacer_reset(&pacer); was_idle=1; carry = 0;
            Uint64 menu_start=SDL_GetPerformanceCounter();
            int applied=display_setting; if(menu.filters_menu && menu.preview<DISPLAY_COUNT) display_setting=menu.preview;
            if(menu.page==UI_CRT && (display_setting<DISPLAY_CRT_LIGHT||display_setting>DISPLAY_CRT_ADVANCED))display_setting=DISPLAY_CRT_PRO;
            SDL_Rect preview_rect={170,50,224,125};
            int drawn=1;
            if(menu.filters_menu||menu.page==UI_CRT) drawn=display_draw(renderer,texture,&display_fx,&preview_rect);
            else {
                /* SDL logical scaling may leave letterbox pixels outside the viewport.
                 * Clear the whole backbuffer every frame, not just the menu rectangle. */
                SDL_SetRenderDrawColor(renderer,0,0,0,255);
                SDL_RenderClear(renderer);
            }
            display_setting=applied;
            if(!drawn) { if(!display_failed)notify(&menu,"FILTER UNAVAILABLE - ORIGINAL");display_failed=1; } else display_failed=0;
            draw_overlay(renderer, &menu, s, dir, 1);
            draw_touch(renderer,&menu,pad);SDL_RenderPresent(renderer);
            Uint32 wait=menu_wait_ms((double)(SDL_GetPerformanceCounter()-menu_start)/(double)freq);
            if(wait)SDL_Delay(wait);
            continue;
        }
        if(was_idle){pacer_reset(&pacer);was_idle=0;dt=0.0;last=SDL_GetPerformanceCounter();now=last;}
        if (menu.block_buttons) input = 0;
        const Uint8 *keys = SDL_GetKeyboardState(NULL);
        int fast = !menu.block_buttons && ((pad && pad_input_down(pad, pad_bindings[PAD_FF])) || keys[SDL_SCANCODE_TAB] || (virtual_mask&TOUCH_FAST));
        int new_speed = fast ? speed_setting : 1;
        if (new_speed != speed) {
            speed = new_speed; snes_setApuScale(s, 1.0 / speed);
            if (audio) SDL_ClearQueuedAudio(audio);
            carry = 0;
        }
        if (auto_setting && states_allowed()) {
            autosave_time += dt > 0.08 ? 0.08 : dt;
            if (autosave_time > 60.0) autosave_time = 60.0;
        } else autosave_time = 0.0;
        int due=pacer_step(&pacer,dt);
        if(!due){
            double work=(double)(SDL_GetPerformanceCounter()-now)/(double)freq;
            SDL_Delay(pacer_wait_ms(&pacer,work));
            continue;
        }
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
        if (auto_setting && states_allowed() && !withdrawal.stage && autosave_time >= 60.0 && player_map(s)) {
            autosave_time = 0;
            notify(&menu, state_io(s, dir, 0, 1) ? "AUTO CHECKPOINT SAVED" : "AUTO SAVE FAILED");
        }
        fit_map_frame=!ra_active && fe4wide_frameMargins(s,&fit_left_limit,&fit_right_limit);
        if(!display_draw(renderer,texture,&display_fx,NULL)) { if(!display_failed)notify(&menu,"FILTER UNAVAILABLE - ORIGINAL");display_failed=1; } else display_failed=0;
        draw_overlay(renderer, &menu, s, dir, speed);
        draw_touch(renderer,&menu,pad);SDL_RenderPresent(renderer);
    }
    if(!withdrawal.stage) save_battery(s);
    cpu_execHook=NULL;
    result = 0;
done:
    if (error) { SDL_Log("FE4: %s", error); SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "FE4 Enhanced Edition", error, window); }
    if (pad) SDL_GameControllerClose(pad);
    if (audio) SDL_CloseAudioDevice(audio);
    display_release(&display_fx);thumb_release();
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
