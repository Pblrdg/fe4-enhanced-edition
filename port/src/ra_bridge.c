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
#include <ctype.h>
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
static int selected_mode=RA_MODE_CASUAL;
static RaAchievement *achievement_list;
static int achievement_count;
static char game_hash[33], notice[64];
static const char *error_status="RETROACHIEVEMENTS ERROR";
static int callback_http, login_kind;
static RaAchievement indicator;
static int indicator_active;
int ra_indicator(RaAchievement *out){if(!started||state!=RA_READY||!indicator_active||!out)return 0;*out=indicator;return 1;}
#define RA_UNLOCK_QUEUE 128
static RaUnlock unlocks[RA_UNLOCK_QUEUE];
static unsigned unlock_read, unlock_count;
static void clear_list(void){free(achievement_list);achievement_list=NULL;achievement_count=0;}
static void copy_ui_string(char *out,size_t n,const char *text){
    if(!n)return;
    size_t j=0;
    if(text)for(size_t i=0;text[i]&&j+1<n;i++){
        unsigned char c=(unsigned char)text[i];
        if(c<32)c=' ';
        if(c>=128){
            if((c&0xc0)==0x80)continue;
            c='?';
        }
        out[j++]=(char)c;
    }
    out[j]=0;
}
static void enqueue_unlock(const rc_client_achievement_t *a){
    if(unlock_count>=RA_UNLOCK_QUEUE)return;
    RaUnlock *u=&unlocks[(unlock_read+unlock_count)%RA_UNLOCK_QUEUE];
    snprintf(u->title,sizeof u->title,"%s",a->title?a->title:"ACHIEVEMENT");
    for(char *p=u->title;*p;p++)if((unsigned char)*p<32||(unsigned char)*p>126)*p='?';
    u->points=a->points;unlock_count++;
}
int ra_take_unlock(RaUnlock *out){
    if(!out||!unlock_count)return 0;
    *out=unlocks[unlock_read];unlock_read=(unlock_read+1)%RA_UNLOCK_QUEUE;unlock_count--;return 1;
}
/* Map known SDK error codes, not arbitrary server text. Older servers may
 * return a generic failure with a credential-specific message. */
static int contains_ci(const char *text,const char *needle){
    if(!text)return 0;
    for(;*text;text++){
        const char *a=text,*b=needle;
        while(*a&&*b&&tolower((unsigned char)*a)==tolower((unsigned char)*b)){a++;b++;}
        if(!*b)return 1;
    }
    return 0;
}
static const char *classify_error(int result,const char *message,int login){
    if(login && (result==RC_INVALID_CREDENTIALS || callback_http==401 ||
      contains_ci(message,"invalid credentials") || contains_ci(message,"invalid username") ||
      contains_ci(message,"invalid password") || contains_ci(message,"incorrect username") ||
      contains_ci(message,"incorrect password") || contains_ci(message,"username or password") ||
      contains_ci(message,"username and password") || contains_ci(message,"user not found") ||
      contains_ci(message,"bad credentials")))return "INCORRECT USERNAME OR PASSWORD";
    if(callback_http==429)return "TOO MANY REQUESTS - TRY LATER";
    if(callback_http>=500)return "RA SERVER UNAVAILABLE - TRY LATER";
    if(result==RC_NO_RESPONSE || callback_http==RC_API_SERVER_RESPONSE_CLIENT_ERROR ||
       callback_http==RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR)return "NETWORK ERROR - CHECK WI-FI";
    if(result==RC_ACCESS_DENIED || callback_http==403)return "ACCESS DENIED - CHECK ACCOUNT";
    if(result==RC_EXPIRED_TOKEN || result==RC_LOGIN_REQUIRED)return "SESSION EXPIRED - SIGN IN AGAIN";
    if(result==RC_NO_GAME_LOADED)return "ROM NOT RECOGNIZED BY RA";
    if(result==RC_INVALID_JSON)return "INVALID RA SERVER RESPONSE";
    return login?"LOGIN FAILED - TRY AGAIN":"GAME SESSION FAILED - TRY AGAIN";
}
static rc_client_async_handle_t *operation;

static void clear_secret(char *s, size_t n) {
    volatile char *p=s; while(n--) *p++=0;
}
#ifndef RA_TRANSPORT_TEST
static jclass bridge;
static jmethodID start_request,poll_request,login_dialog,take_login,cancel_login,cancel_all,store_session,forget_session;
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
        METHOD(store_session,"storeSession","(Landroid/app/Activity;Ljava/lang/String;Ljava/lang/String;)V");
        METHOD(forget_session,"forgetSession","(Landroid/app/Activity;)V");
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
    jsize count=(*e)->GetArrayLength(e,arr);
    int ok=count==2||count==3,kind=1;
    if(count==3){
        jbyteArray marker=(jbyteArray)(*e)->GetObjectArrayElement(e,arr,2);jbyte value=0;
        if(!marker||(*e)->GetArrayLength(e,marker)!=1)ok=0;
        else {(*e)->GetByteArrayRegion(e,marker,0,1,&value);if(value<1||value>3)ok=0;else kind=value;}
        if(marker)(*e)->DeleteLocalRef(e,marker);
    }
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
    return ok?kind:-1;
}
static void transport_store(const char *user,const char *token){
    JNIEnv *e=env_get();if(!e||!bridge||!store_session||!user||!token)return;
    jobject a=SDL_AndroidGetActivity();if(!a)return;
    jstring u=(*e)->NewStringUTF(e,user),t=(*e)->NewStringUTF(e,token);
    if(!clean_exception(e)&&u&&t)(*e)->CallStaticVoidMethod(e,bridge,store_session,a,u,t);
    clean_exception(e);if(u)(*e)->DeleteLocalRef(e,u);if(t)(*e)->DeleteLocalRef(e,t);(*e)->DeleteLocalRef(e,a);
}
static void transport_forget(void){
    JNIEnv *e=env_get();if(!e||!bridge||!forget_session)return;
    jobject a=SDL_AndroidGetActivity();if(!a)return;
    (*e)->CallStaticVoidMethod(e,bridge,forget_session,a);clean_exception(e);(*e)->DeleteLocalRef(e,a);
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
static void transport_store(const char *u,const char *t){(void)u;(void)t;}
static void transport_forget(void){}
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
    int previous_http=callback_http;callback_http=response.http_status_code;
    cb(&response,data);callback_http=previous_http;
}
static void RC_CCONV event_handler(const rc_client_event_t *event,rc_client_t *c){
    (void)c;
    if(!started)return;
    if(event->type==RC_CLIENT_EVENT_ACHIEVEMENT_TRIGGERED&&event->achievement){
        enqueue_unlock(event->achievement);
    }else if(event->type==RC_CLIENT_EVENT_ACHIEVEMENT_PROGRESS_INDICATOR_SHOW||event->type==RC_CLIENT_EVENT_ACHIEVEMENT_PROGRESS_INDICATOR_UPDATE){
        if(event->achievement){
            memset(&indicator,0,sizeof indicator);
            copy_ui_string(indicator.title,sizeof indicator.title,event->achievement->title);
            copy_ui_string(indicator.progress,sizeof indicator.progress,event->achievement->measured_progress);
            indicator_active=1;
        }
    }else if(event->type==RC_CLIENT_EVENT_ACHIEVEMENT_PROGRESS_INDICATOR_HIDE)indicator_active=0;
    else if(event->type==RC_CLIENT_EVENT_DISCONNECTED)snprintf(notice,sizeof notice,"RA: CONNECTION LOST - UNLOCKS PENDING");
    else if(event->type==RC_CLIENT_EVENT_RECONNECTED)snprintf(notice,sizeof notice,"RA: PENDING UNLOCKS SYNCED");
    else if(event->type==RC_CLIENT_EVENT_SERVER_ERROR)snprintf(notice,sizeof notice,"RA: SERVER ERROR - CHECK ACCOUNT");
}
static void RC_CCONV load_done(int result,const char *error,rc_client_t *c,void *data){
    (void)data;
    operation=NULL;
    const rc_client_game_t *g=rc_client_get_game_info(c);
    if(result==RC_OK&&g&&g->id&&g->console_id==RC_CONSOLE_SUPER_NINTENDO&&rc_client_is_game_loaded(c)){
        if(ra_mode_valid())state=RA_READY;
        else {error_status="RA MODE NOT ACCEPTED";state=RA_ERROR;}
    }
    else {error_status=result==RC_OK?"ROM NOT RECOGNIZED BY RA":classify_error(result,error,0);state=RA_ERROR;}
}
static void RC_CCONV login_done(int result,const char *error,rc_client_t *c,void *data){
    (void)data;operation=NULL;
    if(result!=RC_OK){
        error_status=classify_error(result,error,1);
        if(login_kind==3&&(result==RC_INVALID_CREDENTIALS||result==RC_EXPIRED_TOKEN||result==RC_LOGIN_REQUIRED||callback_http==401)){
            transport_forget();error_status="SAVED LOGIN EXPIRED - SIGN IN AGAIN";
        }
        login_kind=0;state=RA_ERROR;return;
    }
    const rc_client_user_t *u=rc_client_get_user_info(c);
    if(login_kind==2&&u&&u->username&&u->token)transport_store(u->username,u->token);
    login_kind=0;
    state=RA_LOADING;
    rc_client_async_handle_t *h=rc_client_begin_load_game(c,game_hash,load_done,NULL);
    if(state==RA_LOADING)operation=h;
}
void ra_init(Snes *s,const uint8_t *rom,size_t size){
    closing=0;indicator_active=0;login_kind=0;machine=s;selected_mode=RA_MODE_CASUAL;unlock_count=unlock_read=0;notice[0]=0;
    if(!rom||!rc_hash_generate_from_buffer(game_hash,RC_CONSOLE_SUPER_NINTENDO,rom,size)||!transport_init())return;
    client=rc_client_create(memory_read,server_call);
    if(!client)return;
    rc_client_set_hardcore_enabled(client,0);
    rc_client_set_unofficial_enabled(client,0);
    rc_client_set_event_handler(client,event_handler);
    state=RA_OFFLINE;
}
int ra_state(void){return state;}
int ra_mode(void){return selected_mode;}
int ra_hardcore_available(void){
    /* Never transmit Hardcore traffic from a distributed build until the
     * project has been reviewed and approved by RetroAchievements.
     * The mock transport never connects to the network. */
#ifdef RA_TRANSPORT_TEST
    return 1;
#else
    return 0;
#endif
}
int ra_select_mode(int mode){
    if(!client || started || (state!=RA_OFFLINE && state!=RA_ERROR) || requests ||
       (mode!=RA_MODE_CASUAL && mode!=RA_MODE_HARDCORE) ||
       (mode==RA_MODE_HARDCORE && !ra_hardcore_available()))return 0;
    ra_disconnect();
    selected_mode=mode;
    rc_client_set_hardcore_enabled(client,mode==RA_MODE_HARDCORE);
    return ra_mode_valid();
}
int ra_mode_valid(void){
    return client && (selected_mode!=RA_MODE_HARDCORE || ra_hardcore_available()) &&
        (rc_client_get_hardcore_enabled(client)!=0)==(selected_mode==RA_MODE_HARDCORE);
}
const char *ra_status(void){
    switch(state){
    case RA_OFFLINE:return "OFFLINE";
    case RA_LOGIN_DIALOG:return "ENTER LOGIN ON ANDROID";
    case RA_SIGNING_IN:return "SIGNING IN...";
    case RA_LOADING:return "IDENTIFYING GAME...";
    case RA_READY:return selected_mode==RA_MODE_HARDCORE?(started?"CONNECTED - HARDCORE":"READY - HARDCORE"):(started?"CONNECTED - CASUAL":"READY - CASUAL");
    case RA_ERROR:return error_status;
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
    clear_list();rc_client_unload_game(client);rc_client_logout(client);
    state=RA_OFFLINE;indicator_active=0;login_kind=0;
}
void ra_forget_login(void){transport_forget();}
void ra_login(void){
    if(!client||started||(state!=RA_OFFLINE&&state!=RA_ERROR))return;
    if(requests){error_status="WAIT FOR PREVIOUS REQUEST";state=RA_ERROR;return;}
    ra_disconnect();
    rc_client_set_hardcore_enabled(client,selected_mode==RA_MODE_HARDCORE && ra_hardcore_available());
    if(!ra_mode_valid()){error_status="RA MODE NOT ACCEPTED";state=RA_ERROR;return;}
    if(transport_login())state=RA_LOGIN_DIALOG;else{error_status="CANNOT OPEN LOGIN DIALOG";state=RA_ERROR;}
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
        callback_http=response.http_status_code;
        r->callback(&response,r->data);
        callback_http=0;free(packet);free(r);
    }
    if(state==RA_LOGIN_DIALOG){
        char user[128]={0},pass[1024]={0};
        int got=transport_credentials(user,sizeof user,pass,sizeof pass);
        if(got>=1&&got<=3){
            login_kind=got;state=RA_SIGNING_IN;
            rc_client_async_handle_t *h=got==3?rc_client_begin_login_with_token(client,user,pass,login_done,NULL):rc_client_begin_login_with_password(client,user,pass,login_done,NULL);
            if(state==RA_SIGNING_IN)operation=h;
        }else if(got<0)state=RA_OFFLINE;
        clear_secret(pass,sizeof pass);
    }
    if(started)rc_client_idle(client);
}
void ra_start(void){if(state==RA_READY&&ra_mode_valid()){started=1;rc_client_reset(client);}}
void ra_frame(void){
    if(!started||!client)return;
    if(ra_mode_valid())rc_client_do_frame(client);
    else {
        /* Do not submit awards under an unexpected mode. */
        started=0;clear_list();rc_client_unload_game(client);rc_client_logout(client);
        error_status="RA MODE CHANGED - RESTART APP";state=RA_ERROR;
        snprintf(notice,sizeof notice,"RA STOPPED - RESTART APP");
    }
}
const char *ra_notice(void){static char out[64];if(!notice[0])return NULL;memcpy(out,notice,sizeof out);notice[0]=0;return out;}
/* Save-state support is intentionally limited to verified active Casual sessions.
 * Never deserialize runtime progress inside Hardcore, even from a caller bug. */
int ra_can_state(void){
    return started&&state==RA_READY&&selected_mode==RA_MODE_CASUAL&&ra_mode_valid();
}
size_t ra_progress_size(void){return ra_can_state()?rc_client_progress_size(client):0;}
int ra_progress_save(uint8_t *data,size_t n){
    return ra_can_state()&&data&&n&&n<=4*1024*1024&&rc_client_serialize_progress_sized(client,data,n)==RC_OK;
}
int ra_progress_load(const uint8_t *data,size_t n){
    return ra_can_state()&&data&&n&&n<=4*1024*1024&&rc_client_deserialize_progress_sized(client,data,n)==RC_OK;
}
void ra_stop_tracking(void){
    if(!client)return;
    started=0;clear_list();rc_client_unload_game(client);rc_client_logout(client);
    error_status="RA TRACKING STOPPED - RESTART APP";state=RA_ERROR;
    snprintf(notice,sizeof notice,"RA STOPPED - RESTART APP");
}
int ra_list_refresh(void){
    clear_list();
    if(state!=RA_READY||!ra_mode_valid())return 0;
    rc_client_achievement_list_t *list=rc_client_create_achievement_list(client,RC_CLIENT_ACHIEVEMENT_CATEGORY_CORE,RC_CLIENT_ACHIEVEMENT_LIST_GROUPING_PROGRESS);
    if(!list)return 0;
    size_t total=0;
    for(uint32_t b=0;b<list->num_buckets;b++){
        total+=list->buckets[b].num_achievements;
        if(total>20000){rc_client_destroy_achievement_list(list);return 0;}
    }
    if(total&&! (achievement_list=calloc(total,sizeof *achievement_list))){rc_client_destroy_achievement_list(list);return 0;}
    for(uint32_t b=0;b<list->num_buckets;b++){
        const rc_client_achievement_bucket_t *bucket=&list->buckets[b];
        for(uint32_t i=0;i<bucket->num_achievements;i++){
            const rc_client_achievement_t *a=bucket->achievements[i];
            if(!a)continue;
            RaAchievement *out=&achievement_list[achievement_count++];
            copy_ui_string(out->title,sizeof out->title,a->title);
            copy_ui_string(out->description,sizeof out->description,a->description);
            copy_ui_string(out->progress,sizeof out->progress,a->measured_progress);
            out->points=a->points;
            out->unlocked=(a->unlocked&(selected_mode==RA_MODE_HARDCORE?RC_CLIENT_ACHIEVEMENT_UNLOCKED_HARDCORE:RC_CLIENT_ACHIEVEMENT_UNLOCKED_BOTH))!=0;
            out->pending=bucket->bucket_type==RC_CLIENT_ACHIEVEMENT_BUCKET_UNSYNCED;
            out->unsupported=a->state==RC_CLIENT_ACHIEVEMENT_STATE_DISABLED;
            out->challenge=bucket->bucket_type==RC_CLIENT_ACHIEVEMENT_BUCKET_ACTIVE_CHALLENGE;
        }
    }
    rc_client_destroy_achievement_list(list);
    return 1;
}
int ra_list_count(void){return achievement_count;}
int ra_list_entry(int index,RaAchievement *out){
    if(!out||index<0||index>=achievement_count||state!=RA_READY)return 0;
    *out=achievement_list[index];return 1;
}
void ra_shutdown(void){
    clear_list();closing=1;
    if(client){
        if(operation){rc_client_abort_async(client,operation);operation=NULL;}
        /* Complete requests with a terminal error while the SDK is still alive.
         * Award callbacks are not all represented by async handles. */
        const char *body="{\"Success\":false,\"Error\":\"Session closed\"}";
        rc_api_server_response_t failure={body,strlen(body),400};
        while(requests){Request *r=requests;requests=r->next;r->callback(&failure,r->data);free(r);}
        rc_client_destroy(client);client=NULL;
    }
    transport_close();indicator_active=0;login_kind=0;state=RA_UNAVAILABLE;started=0;selected_mode=RA_MODE_CASUAL;machine=NULL;operation=NULL;unlock_count=unlock_read=0;notice[0]=0;
}
#endif
