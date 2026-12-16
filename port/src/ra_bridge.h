/* Optional RetroAchievements integration. No service credentials or game assets. */
#ifndef FE4_RA_BRIDGE_H
#define FE4_RA_BRIDGE_H
#include <stddef.h>
#include <stdint.h>
#include "snes.h"
enum { RA_UNAVAILABLE, RA_OFFLINE, RA_LOGIN_DIALOG, RA_SIGNING_IN, RA_LOADING, RA_READY, RA_ERROR };
#ifdef FE4_ENABLE_RA
void ra_init(Snes *s, const uint8_t *rom, size_t size);
int ra_state(void);
const char *ra_status(void);
const char *ra_user(void);
void ra_summary(char *buf, size_t size);
void ra_login(void);
void ra_disconnect(void);
void ra_pump(void);
void ra_start(void);
void ra_frame(void);
const char *ra_notice(void);
void ra_shutdown(void);
#else
static inline void ra_init(Snes *s,const uint8_t *rom,size_t size){(void)s;(void)rom;(void)size;}
static inline int ra_state(void){return RA_UNAVAILABLE;}
static inline const char *ra_status(void){return "NOT AVAILABLE IN THIS BUILD";}
static inline const char *ra_user(void){return "";}
static inline void ra_summary(char *b,size_t n){if(n)b[0]=0;}
static inline void ra_login(void){}
static inline void ra_disconnect(void){}
static inline void ra_pump(void){}
static inline void ra_start(void){}
static inline void ra_frame(void){}
static inline const char *ra_notice(void){return 0;}
static inline void ra_shutdown(void){}
#endif
#endif
