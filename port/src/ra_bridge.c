/* RetroAchievements integration for an SDL2 frontend, using rcheevos 11.6.0.
 * All SDK operations, including network completions, run on the emulator thread.
 * The Java transport performs HTTPS and the login dialog on Android.
 */
#ifdef FE4_ENABLE_RA
#include "ra_bridge.h"
#include "rc_client.h"
#include "rc_hash.h"
#include "rc_consoles.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL.h>
#ifndef RA_TRANSPORT_TEST
#include <jni.h>
#include <SDL_system.h>
#endif

typedef struct Request {
    int id;
    rc_client_server_callback_t callback;
    void *data;
    struct Request *next;
} Request;
static Request *requests;
static int next_id=1;
static Snes *machine;
static rc_client_t *client;
static int state=RA_UNAVAILABLE, started, closing;
static char game_hash[33], notice[64];
static rc_client_async_handle_t *operation;

static void clear_secret(char *s, size_t n) {
    volatile char *p=s; while(n--) *p++=0;
}
#ifndef RA_TRANSPORT_TEST
static jclass bridge;
static jmethodID start_request,poll_request,login_dialog,take_login,cancel_login,cancel_all;
static JNIEnv *env_get(void){return (JNIEnv*)SDL_AndroidGetJNIEnv();}
static int clean_exception(JNIEnv *e){
    if((*e)->ExceptionCheck(e)){(*e)->ExceptionClear(e);return 1;}return 0;
}
static int transport_init(void){
    JNIEnv *e=env_get();
    if(!e)return 0;
    jobject activity=SDL_AndroidGetActivity();
    if(!activity)return 0;
    jclass cls=(*e)->GetObjectClass(e,activity);
    jobject loader=NULL; jclass lc=NULL,local=NULL;
    jstring name=NULL; jmethodID get_loader=NULL,load=NULL;
    if(cls)get_loader=(*e)->GetMethodID(e,cls,"getClassLoader","()Ljava/lang/ClassLoader;");
    if(get_loader)loader=(*e)->CallObjectMethod(e,activity,get_loader);
    if(loader)lc=(*e)->GetObjectClass(e,loader);
    if(lc)load=(*e)->GetMethodID(e,lc,"loadClass","(Ljava/lang/String;)Ljava/lang/Class;");
    if(load)name=(*e)->NewStringUTF(e,"org.libsdl.app.RaTransport");
    if(name)local=(jclass)(*e)->CallObjectMethod(e,loader,load,name);
    if(local)bridge=(jclass)(*e)->NewGlobalRef(e,local);
    if(bridge && !clean_exception(e)){
#define METHOD(var,n,sig) var=(*e)->GetStaticMethodID(e,bridge,n,sig); if(clean_exception(e))var=NULL
        METHOD(start_request,"startRequest","(ILjava/lang/String;Ljava/lang/String;Ljava/lang/String;)V");
        METHOD(poll_request,"poll","(I)[B");
        METHOD(login_dialog,"requestLogin","(Landroid/app/Activity;)V");
        METHOD(take_login,"takeLogin","()[[B");
        METHOD(cancel_login,"cancelLogin","()V");
        METHOD(cancel_all,"cancelAll","()V");
#undef METHOD
    }
    clean_exception(e);
    if(name)(*e)->DeleteLocalRef(e,name);
    if(local)(*e)->DeleteLocalRef(e,local);
    if(lc)(*e)->DeleteLocalRef(e,lc);
    if(loader)(*e)->DeleteLocalRef(e,loader);
    if(cls)(*e)->DeleteLocalRef(e,cls);
    (*e)->DeleteLocalRef(e,activity);
    return bridge && start_request && poll_request && login_dialog && take_login && cancel_login && cancel_all;
}
static int transport_send(int id,const char *url,const char *post,const char *type){
    JNIEnv *e=env_get(); if(!e||!bridge)return 0;
    jstring u=(*e)->NewStringUTF(e,url);
    jstring p=post?(*e)->NewStringUTF(e,post):NULL;
    jstring t=type?(*e)->NewStringUTF(e,type):NULL;
    int ok=!clean_exception(e)&&u&&(!post||p)&&(!type||t);
    if(ok){(*e)->CallStaticVoidMethod(e,bridge,start_request,id,u,p,t);ok=!clean_exception(e);}
    if(u)(*e)->DeleteLocalRef(e,u);if(p)(*e)->DeleteLocalRef(e,p);if(t)(*e)->DeleteLocalRef(e,t);
    return ok;
}
/* NULL = in flight; a packet contains four big-endian status bytes followed by body. */
static unsigned char *transport_poll(int id,size_t *len){
    JNIEnv *e=env_get(); *len=0;
    if(!e||!bridge)return NULL;
    jbyteArray arr=(jbyteArray)(*e)->CallStaticObjectMethod(e,bridge,poll_request,id);
    if(clean_exception(e)||!arr)return NULL;
    jsize n=(*e)->GetArrayLength(e,arr);
    unsigned char *p=malloc((size_t)n+1);
    if(p){(*e)->GetByteArrayRegion(e,arr,0,n,(jbyte*)p);p[n]=0;*len=(size_t)n;}
    if(clean_exception(e)){free(p);p=NULL;}
    (*e)->DeleteLocalRef(e,arr);
    if(!p){p=calloc(1,5);if(p)*len=4;}
    return p;
}
static int transport_login(void){
    JNIEnv *e=env_get(); if(!e||!bridge)return 0;
    jobject activity=SDL_AndroidGetActivity(); if(!activity)return 0;
    (*e)->CallStaticVoidMethod(e,bridge,login_dialog,activity);
    (*e)->DeleteLocalRef(e,activity);return !clean_exception(e);
}
/* 0 pending, -1 canceled/invalid, 1 credentials. UTF-8, not JNI modified UTF-8. */
static int transport_credentials(char *user,size_t un,char *pass,size_t pn){
    JNIEnv *e=env_get();if(!e||!bridge)return -1;
    jobjectArray arr=(jobjectArray)(*e)->CallStaticObjectMethod(e,bridge,take_login);
    if(clean_exception(e))return -1;
    if(!arr)return 0;
    int ok=(*e)->GetArrayLength(e,arr)==2;
    for(int i=0;i<2&&ok;i++){
        jbyteArray a=(jbyteArray)(*e)->GetObjectArrayElement(e,arr,i);
        if(!a){ok=0;break;}
        jsize n=(*e)->GetArrayLength(e,a);
        char *dst=i?pass:user;size_t cap=i?pn:un;
        if(n<=0||(size_t)n>=cap)ok=0;
        else {
            (*e)->GetByteArrayRegion(e,a,0,n,(jbyte*)dst);
            dst[n]=0;if(strlen(dst)!=(size_t)n)ok=0;
            if(i){jbyte zeros[1024]={0};(*e)->SetByteArrayRegion(e,a,0,n,zeros);}
        }
        (*e)->DeleteLocalRef(e,a);
    }
    (*e)->DeleteLocalRef(e,arr);if(clean_exception(e))ok=0;
    return ok?1:-1;
}
static void transport_cancel_login(void){
    JNIEnv *e=env_get();if(e&&bridge){(*e)->CallStaticVoidMethod(e,bridge,cancel_login);clean_exception(e);}
}
static void transport_close(void){
    JNIEnv *e=env_get();if(e&&bridge){if(cancel_all)(*e)->CallStaticVoidMethod(e,bridge,cancel_all);clean_exception(e);(*e)->DeleteGlobalRef(e,bridge);}bridge=NULL;
}
#else
/* A deterministic transport is supplied by the native test harness. */
extern int transport_init(void);
extern int transport_send(int,const char*,const char*,const char*);
extern unsigned char *transport_poll(int,size_t*);
extern int transport_login(void);
extern int transport_credentials(char*,size_t,char*,size_t);
extern void transport_cancel_login(void);
extern void transport_close(void);
#endif

static uint32_t RC_CCONV memory_read(uint32_t address,uint8_t *buffer,uint32_t count,rc_client_t *c){
    (void)c;if(!machine||!buffer)return 0;
    uint32_t copied=0;
    if(address<sizeof machine->ram){
        uint32_t n=(uint32_t)sizeof machine->ram-address;if(n>count)n=count;
        memcpy(buffer,machine->ram+address,n);copied=n;address+=n;
    }
    if(copied<count&&address>=0x20000&&address<0x40000&&machine->cart&&machine->cart->ram){
        uint32_t off=address-0x20000;
        if(off<machine->cart->ramSize){
            uint32_t n=machine->cart->ramSize-off;
            if(n>count-copied)n=count-copied;
            if(n>0x40000-address)n=0x40000-address;
            memcpy(buffer+copied,machine->cart->ram+off,n);copied+=n;
        }
    }
    return copied;
}
static void RC_CCONV server_call(const rc_api_request_t *req,rc_client_server_callback_t cb,void *data,rc_client_t *c){
    (void)c;
    if(closing){
        const char *body="{\"Success\":false,\"Error\":\"Session closed\"}";
        rc_api_server_response_t response={body,strlen(body),400};cb(&response,data);return;
    }
    Request *r=calloc(1,sizeof *r);
    if(r&&next_id<2147483647){
        r->id=next_id++;r->callback=cb;r->data=data;
        if(transport_send(r->id,req->url,req->post_data,req->content_type)){
            r->next=requests;requests=r;return;
        }
    }
    free(r);
    rc_api_server_response_t response={"",0,RC_API_SERVER_RESPONSE_CLIENT_ERROR};
    cb(&response,data);
}
static void RC_CCONV event_handler(const rc_client_event_t *event,rc_client_t *c){
    (void)c;
    if(!started)return;
    if(event->type==RC_CLIENT_EVENT_ACHIEVEMENT_TRIGGERED&&event->achievement){
        snprintf(notice,sizeof notice,"RA: %.57s",event->achievement->title);
        for(char *p=notice;*p;p++)if((unsigned char)*p<32||(unsigned char)*p>126)*p='?';
    }else if(event->type==RC_CLIENT_EVENT_DISCONNECTED)snprintf(notice,sizeof notice,"RA: CONNECTION LOST - UNLOCKS PENDING");
    else if(event->type==RC_CLIENT_EVENT_RECONNECTED)snprintf(notice,sizeof notice,"RA: PENDING UNLOCKS SYNCED");
    else if(event->type==RC_CLIENT_EVENT_SERVER_ERROR)snprintf(notice,sizeof notice,"RA: SERVER ERROR - CHECK ACCOUNT");
}
static void RC_CCONV load_done(int result,const char *error,rc_client_t *c,void *data){
    (void)error;(void)data;
    operation=NULL;
    const rc_client_game_t *g=rc_client_get_game_info(c);
    if(result==RC_OK&&g&&g->id&&g->console_id==RC_CONSOLE_SUPER_NINTENDO&&rc_client_is_game_loaded(c))state=RA_READY;
    else state=RA_ERROR;
}
static void RC_CCONV login_done(int result,const char *error,rc_client_t *c,void *data){
    (void)error;(void)data;operation=NULL;
    if(result!=RC_OK){state=RA_ERROR;return;}
    state=RA_LOADING;
    rc_client_async_handle_t *h=rc_client_begin_load_game(c,game_hash,load_done,NULL);
    if(state==RA_LOADING)operation=h;
}
void ra_init(Snes *s,const uint8_t *rom,size_t size){
    closing=0;machine=s;
    if(!rom||!rc_hash_generate_from_buffer(game_hash,RC_CONSOLE_SUPER_NINTENDO,rom,size)||!transport_init())return;
    client=rc_client_create(memory_read,server_call);
    if(!client)return;
    rc_client_set_hardcore_enabled(client,0);
    rc_client_set_unofficial_enabled(client,0);
    rc_client_set_event_handler(client,event_handler);
    state=RA_OFFLINE;
}
int ra_state(void){return state;}
const char *ra_status(void){
    switch(state){
    case RA_OFFLINE:return "OFFLINE";
    case RA_LOGIN_DIALOG:return "ENTER LOGIN ON ANDROID";
    case RA_SIGNING_IN:return "SIGNING IN...";
    case RA_LOADING:return "IDENTIFYING GAME...";
    case RA_READY:return started?"CONNECTED - CASUAL":"READY - CASUAL";
    case RA_ERROR:return "LOGIN / GAME / NETWORK ERROR";
    default:return "NOT AVAILABLE IN THIS BUILD";
    }
}
const char *ra_user(void){
    const rc_client_user_t *u=client?rc_client_get_user_info(client):NULL;
    return u&&u->username?u->username:"";
}
void ra_summary(char *out,size_t size){
    if(state!=RA_READY){if(size)out[0]=0;return;}
    rc_client_user_game_summary_t s={0};rc_client_get_user_game_summary(client,&s);
    snprintf(out,size,"%u/%u UNLOCKED - %u PTS",s.num_unlocked_achievements,s.num_core_achievements,s.points_unlocked);
}
void ra_disconnect(void){
    if(!client||started)return;
    if(state==RA_LOGIN_DIALOG)transport_cancel_login();
    if(operation){rc_client_abort_async(client,operation);operation=NULL;}
    rc_client_unload_game(client);rc_client_logout(client);
    state=RA_OFFLINE;
}
void ra_login(void){
    if(!client||started||(state!=RA_OFFLINE&&state!=RA_ERROR))return;
    if(requests){state=RA_ERROR;return;}
    ra_disconnect();
    state=transport_login()?RA_LOGIN_DIALOG:RA_ERROR;
}
void ra_pump(void){
    if(!client)return;
    /* Detach before calling SDK, which may synchronously enqueue more requests. */
    Request *old=requests;requests=NULL;
    while(old){
        Request *r=old;old=r->next;size_t len=0;
        unsigned char *packet=transport_poll(r->id,&len);
        if(!packet){r->next=requests;requests=r;continue;}
        int code=0;
        if(len>=4)code=(int)(((uint32_t)packet[0]<<24)|((uint32_t)packet[1]<<16)|((uint32_t)packet[2]<<8)|packet[3]);
        rc_api_server_response_t response={len>=4?(char*)packet+4:"",len>=4?len-4:0,code?code:RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR};
        r->callback(&response,r->data);free(packet);free(r);
    }
    if(state==RA_LOGIN_DIALOG){
        char user[128]={0},pass[1024]={0};
        int got=transport_credentials(user,sizeof user,pass,sizeof pass);
        if(got==1){
            state=RA_SIGNING_IN;
            rc_client_async_handle_t *h=rc_client_begin_login_with_password(client,user,pass,login_done,NULL);
            if(state==RA_SIGNING_IN)operation=h;
        }else if(got<0)state=RA_OFFLINE;
        clear_secret(pass,sizeof pass);
    }
    if(started)rc_client_idle(client);
}
void ra_start(void){if(state==RA_READY&&client){started=1;rc_client_reset(client);}}
void ra_frame(void){if(started&&client)rc_client_do_frame(client);}
const char *ra_notice(void){static char out[64];if(!notice[0])return NULL;memcpy(out,notice,sizeof out);notice[0]=0;return out;}
void ra_shutdown(void){
    closing=1;
    if(client){
        if(operation){rc_client_abort_async(client,operation);operation=NULL;}
        /* Complete requests with a terminal error while the SDK is still alive.
         * Award callbacks are not all represented by async handles. */
        const char *body="{\"Success\":false,\"Error\":\"Session closed\"}";
        rc_api_server_response_t failure={body,strlen(body),400};
        while(requests){Request *r=requests;requests=r->next;r->callback(&failure,r->data);free(r);}
        rc_client_destroy(client);client=NULL;
    }
    transport_close();state=RA_UNAVAILABLE;started=0;machine=NULL;operation=NULL;
}
#endif
