package org.libsdl.app;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.os.Build;
import android.os.Vibrator;
import android.os.VibrationEffect;
import java.io.InputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.OutputStream;

/** Android system document picker for the offline battery save and local ROM import.
 * No filesystem permissions, downloads, account export or checkpoints. */
public class FE4Activity extends SDLActivity {
    private static final int REQUEST_EXPORT=7410, REQUEST_IMPORT=7411, REQUEST_ROM=7412, BYTES=8192;
    private static final int ROM_BYTES=8*1024*1024;
    private boolean busy;
    private byte[] exportData, result;

    public void fe4Vibrate() {
        runOnUiThread(() -> {
            try {
                Vibrator v=(Vibrator)getSystemService(Context.VIBRATOR_SERVICE);
                if(v!=null&&v.hasVibrator()){
                    if(Build.VERSION.SDK_INT>=26)v.vibrate(VibrationEffect.createOneShot(25,VibrationEffect.DEFAULT_AMPLITUDE));
                    else v.vibrate(25);
                }
            } catch(Exception ignored) {}
        });
    }
    public synchronized boolean fe4Document(boolean importing,byte[] data) {
        if(busy||result!=null||(!importing&&(data==null||data.length!=BYTES)))return false;
        busy=true;exportData=importing?null:data.clone();
        runOnUiThread(() -> {
            try {
                Intent intent=new Intent(importing?Intent.ACTION_OPEN_DOCUMENT:Intent.ACTION_CREATE_DOCUMENT);
                intent.addCategory(Intent.CATEGORY_OPENABLE);
                intent.setType("application/octet-stream");
                if(importing)intent.setType("*/*");
                else intent.putExtra(Intent.EXTRA_TITLE,"fe4-naga.srm");
                startActivityForResult(intent,importing?REQUEST_IMPORT:REQUEST_EXPORT);
            } catch(Exception ignored){finishDocument(new byte[]{4});}
        });
        return true;
    }
    /** Release-safe local ROM selection. Native code validates the file hash
     * and atomically promotes it; no URL, download or storage permission. */
    public synchronized boolean fe4RomDocument(){
        if(busy||result!=null)return false;
        busy=true;exportData=null;
        runOnUiThread(() -> {
            try {
                Intent intent=new Intent(Intent.ACTION_OPEN_DOCUMENT);
                intent.addCategory(Intent.CATEGORY_OPENABLE);
                intent.setType("*/*");
                startActivityForResult(intent,REQUEST_ROM);
            }catch(Exception ignored){finishDocument(new byte[]{4});}
        });
        return true;
    }
    private boolean stageRom(android.net.Uri uri){
        File staging=new File(getFilesDir(),"fe4-naga.import");
        boolean ok=false;
        try(InputStream in=getContentResolver().openInputStream(uri)){
            if(in==null)return false;
            try(FileOutputStream out=new FileOutputStream(staging,false)){
                byte[] buf=new byte[32768];int total=0;
                while(total<ROM_BYTES){
                    int n=in.read(buf,0,Math.min(buf.length,ROM_BYTES-total));
                    if(n<=0)return false;
                    out.write(buf,0,n);total+=n;
                }
                if(in.read()!=-1)return false;
                out.flush();out.getFD().sync();
            }
            ok=true;return true;
        }catch(Exception ignored){return false;}
        finally{if(!ok)staging.delete();}
    }
    private synchronized void finishDocument(byte[] bytes){exportData=null;result=bytes;busy=false;}
    public synchronized byte[] fe4DocumentResult(){byte[] r=result;result=null;return r;}
    @Override public void onActivityResult(int request,int code,Intent intent){
        super.onActivityResult(request,code,intent);
        if(request!=REQUEST_IMPORT&&request!=REQUEST_EXPORT&&request!=REQUEST_ROM)return;
        if(code!=Activity.RESULT_OK||intent==null||intent.getData()==null){finishDocument(new byte[]{3});return;}
        final android.net.Uri uri=intent.getData();
        final byte[] snapshot;
        synchronized(this){snapshot=exportData;}
        new Thread(() -> {
            byte[] r={4};
            try {
                if(request==REQUEST_ROM){
                    if(stageRom(uri))r=new byte[]{1};
                }else if(request==REQUEST_IMPORT){
                    byte[] incoming=new byte[BYTES+1];int pos=1;
                    try(InputStream in=getContentResolver().openInputStream(uri)){
                        if(in==null)throw new java.io.IOException();
                        while(pos<incoming.length){int n=in.read(incoming,pos,incoming.length-pos);if(n<=0)break;pos+=n;}
                        if(pos==incoming.length&&in.read()==-1){incoming[0]=2;r=incoming;}
                    }
                }else if(snapshot!=null){
                    try(OutputStream out=getContentResolver().openOutputStream(uri,"wt")){
                        if(out==null)throw new java.io.IOException();
                        out.write(snapshot);out.flush();
                    }
                    r=new byte[]{1};
                }
            }catch(Exception ignored){}
            finishDocument(r);
        },"FE4-save-document").start();
    }
}
