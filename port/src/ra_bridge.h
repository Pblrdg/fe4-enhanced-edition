/* Optional RetroAchievements integration. No service credentials or game assets. */
#ifndef FE4_RA_BRIDGE_H
#define FE4_RA_BRIDGE_H
#include <stddef.h>
#include <stdint.h>
#include "snes.h"
enum { RA_UNAVAILABLE, RA_OFFLINE, RA_LOGIN_DIALOG, RA_SIGNING_IN, RA_LOADING, RA_READY, RA_ERROR };
enum { RA_MODE_CASUAL, RA_MODE_HARDCORE };
/* Hardcore is available only in the isolated mock-transport test build. */
typedef struct { char title[96]; unsigned points; } RaUnlock;
typedef struct {
    char title[96], description[256], progress[24];
    unsigned points;
    int unlocked, pending, unsupported, challenge;
} RaAchievement;
#ifdef FE4_ENABLE_RA
void ra_init(Snes *s, const uint8_t *rom, size_t size);
int ra_state(void);
int ra_mode(void);
int ra_hardcore_available(void);
int ra_select_mode(int mode);
int ra_mode_valid(void);
const char *ra_status(void);
const char *ra_user(void);
void ra_summary(char *buf, size_t size);
void ra_login(void);
void ra_forget_login(void);
int ra_indicator(RaAchievement *out);
void ra_disconnect(void);
void ra_pump(void);
void ra_start(void);
void ra_frame(void);
const char *ra_notice(void);
int ra_take_unlock(RaUnlock *out);
int ra_can_state(void);
size_t ra_progress_size(void);
int ra_progress_save(uint8_t *data,size_t n);
int ra_progress_load(const uint8_t *data,size_t n);
void ra_stop_tracking(void);
int ra_list_refresh(void);
int ra_list_count(void);
int ra_list_entry(int index,RaAchievement *out);
void ra_shutdown(void);
#else
static inline void ra_init(Snes *s,const uint8_t *rom,size_t size){(void)s;(void)rom;(void)size;}
static inline int ra_state(void){return RA_UNAVAILABLE;}
static inline int ra_mode(void){return RA_MODE_CASUAL;}
static inline int ra_hardcore_available(void){return 0;}
static inline int ra_select_mode(int mode){(void)mode;return 0;}
static inline int ra_mode_valid(void){return 0;}
static inline const char *ra_status(void){return "NOT AVAILABLE IN THIS BUILD";}
static inline const char *ra_user(void){return "";}
static inline void ra_summary(char *b,size_t n){if(n)b[0]=0;}
static inline void ra_login(void){}
static inline void ra_forget_login(void){}
static inline int ra_indicator(RaAchievement *out){(void)out;return 0;}
static inline void ra_disconnect(void){}
static inline void ra_pump(void){}
static inline void ra_start(void){}
static inline void ra_frame(void){}
static inline const char *ra_notice(void){return 0;}
static inline int ra_take_unlock(RaUnlock *out){(void)out;return 0;}
static inline int ra_can_state(void){return 0;}
static inline size_t ra_progress_size(void){return 0;}
static inline int ra_progress_save(uint8_t *d,size_t n){(void)d;(void)n;return 0;}
static inline int ra_progress_load(const uint8_t *d,size_t n){(void)d;(void)n;return 0;}
static inline void ra_stop_tracking(void){}
static inline int ra_list_refresh(void){return 0;}
static inline int ra_list_count(void){return 0;}
static inline int ra_list_entry(int i,RaAchievement *o){(void)i;(void)o;return 0;}
static inline void ra_shutdown(void){}
#endif
#endif
