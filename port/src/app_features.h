#ifndef FE4_APP_FEATURES_H
#define FE4_APP_FEATURES_H
#include <stdint.h>
#define APP_SAVE_BYTES 8192
/* JNI methods are reached only on Android. Desktop/native tests remain offline. */
#ifdef __ANDROID__
#include <jni.h>
#include <SDL_system.h>
static inline int app_exception(JNIEnv *e){if((*e)->ExceptionCheck(e)){(*e)->ExceptionClear(e);return 1;}return 0;}
static inline void app_vibrate(void){
    JNIEnv *e=SDL_AndroidGetJNIEnv();if(!e)return;
    jobject a=SDL_AndroidGetActivity();if(!a)return;
    jclass c=(*e)->GetObjectClass(e,a);
    jmethodID m=c?(*e)->GetMethodID(e,c,"fe4Vibrate","()V"):NULL;
    if(m)(*e)->CallVoidMethod(e,a,m);
    app_exception(e);if(c)(*e)->DeleteLocalRef(e,c);(*e)->DeleteLocalRef(e,a);
}
static inline int app_document_start(int importing,const uint8_t *data){
    JNIEnv *e=SDL_AndroidGetJNIEnv();if(!e)return 0;
    jobject a=SDL_AndroidGetActivity();if(!a)return 0;
    jclass c=(*e)->GetObjectClass(e,a);
    jmethodID m=c?(*e)->GetMethodID(e,c,"fe4Document","(Z[B)Z"):NULL;
    jbyteArray b=NULL;int ok=0;
    if(m&&!importing){b=(*e)->NewByteArray(e,APP_SAVE_BYTES);if(b)(*e)->SetByteArrayRegion(e,b,0,APP_SAVE_BYTES,(const jbyte*)data);}
    if(!app_exception(e)&&m&&(importing||b))ok=(*e)->CallBooleanMethod(e,a,m,(jboolean)importing,b);
    if(app_exception(e))ok=0;
    if(b)(*e)->DeleteLocalRef(e,b);if(c)(*e)->DeleteLocalRef(e,c);(*e)->DeleteLocalRef(e,a);return ok;
}
/* Open the Android system picker for a ROM, only at startup. */
static inline int app_rom_start(void){
    JNIEnv *e=SDL_AndroidGetJNIEnv();if(!e)return 0;
    jobject a=SDL_AndroidGetActivity();if(!a)return 0;
    jclass c=(*e)->GetObjectClass(e,a);
    jmethodID m=c?(*e)->GetMethodID(e,c,"fe4RomDocument","()Z"):NULL;
    int ok=0;
    if(!app_exception(e)&&m)ok=(*e)->CallBooleanMethod(e,a,m);
    if(app_exception(e))ok=0;
    if(c)(*e)->DeleteLocalRef(e,c);(*e)->DeleteLocalRef(e,a);return ok;
}
/* 0 pending, 1 exported or staged ROM, 2 imported, 3 canceled, 4 error. */
static inline int app_document_poll(uint8_t data[APP_SAVE_BYTES]){
    JNIEnv *e=SDL_AndroidGetJNIEnv();if(!e)return 4;
    jobject a=SDL_AndroidGetActivity();if(!a)return 4;
    jclass c=(*e)->GetObjectClass(e,a);
    jmethodID m=c?(*e)->GetMethodID(e,c,"fe4DocumentResult","()[B"):NULL;
    jbyteArray b=m?(jbyteArray)(*e)->CallObjectMethod(e,a,m):NULL;int status=m?0:4;
    if(!app_exception(e)&&b){
        jsize n=(*e)->GetArrayLength(e,b);jbyte k=0;
        if(n>0)(*e)->GetByteArrayRegion(e,b,0,1,&k);
        if(k==2&&n==APP_SAVE_BYTES+1){(*e)->GetByteArrayRegion(e,b,1,APP_SAVE_BYTES,(jbyte*)data);status=2;}
        else if(n==1&&k>=1&&k<=4&&k!=2)status=k;
        else status=4;
    }
    if(app_exception(e))status=4;
    if(b)(*e)->DeleteLocalRef(e,b);if(c)(*e)->DeleteLocalRef(e,c);(*e)->DeleteLocalRef(e,a);return status;
}
#else
static inline void app_vibrate(void){}
static inline int app_document_start(int importing,const uint8_t *data){(void)importing;(void)data;return 0;}
static inline int app_document_poll(uint8_t *data){(void)data;return 0;}
#endif
#endif
