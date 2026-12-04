package com.mundox.wormspace.core;
import java.io.*;
import java.util.*;
import java.util.zip.*;
/** Bounded native Mundo X state operator with classical fallback and references. */
public final class SeedCore {
    public static final int BLOCK=256*1024;
    static {System.loadLibrary("wormspace");}
    private static native byte[] encodeNative(byte[] raw,long off) throws IOException;
    private static native byte[] decodeNative(byte[] record,long off,int n) throws IOException;
    private static native byte[] generateNative(long seed,long off,int n) throws IOException;
    public static byte[] generate(long seed,long off,int n)throws IOException{
        if(n<0||n>BLOCK||off<0)throw new IOException("Generator range");
        return generateNative(seed,off,n);
    }
    // A separate dictionary on each peer. No persistent shared data or
    // assumption that the remote phone has cached an earlier transfer.
    private final byte[][] cache=new byte[16][];
    private long index=0;
    private void remember(byte[] raw){cache[(int)(index%cache.length)]=raw.clone();index++;}
    public byte[] encode(byte[] raw,long off)throws IOException{
        if(raw.length==0||raw.length>BLOCK)throw new IOException("Block length");
        byte[] best=encodeNative(raw,off);
        if(best.length>9){
            for(int i=1;i<=cache.length&&i<=index;i++){
                if(Arrays.equals(raw,cache[(int)((index-i)%cache.length)])){
                    best=new byte[]{7,(byte)i};break;
                }
            }
        }
        // Exact zlib fallback. A compact native rule never needs a zlib pass.
        if(best.length>256){
            Deflater d=new Deflater(1);
            try{
                d.setInput(raw);d.finish();
                ByteArrayOutputStream b=new ByteArrayOutputStream(Math.min(best.length,65536));b.write(6);
                byte[] tmp=new byte[16384];
                while(!d.finished()&&b.size()<best.length){
                    int k=d.deflate(tmp);if(k<=0)break;b.write(tmp,0,k);
                }
                if(d.finished()&&b.size()<best.length)best=b.toByteArray();
            }finally{d.end();}
        }
        remember(raw);return best;
    }
    public byte[] decode(byte[] record,long off,int n)throws IOException{
        if(n<1||n>BLOCK||record.length<1||record.length>n+1)throw new IOException("Record bounds");
        int type=record[0]&255;byte[] raw;
        if(type==7){
            if(record.length!=2)throw new IOException("Reference length");
            int distance=record[1]&255;
            if(distance<1||distance>cache.length||distance>index)throw new IOException("Reference out of range");
            byte[] previous=cache[(int)((index-distance)%cache.length)];
            if(previous==null||previous.length!=n)throw new IOException("Reference size");
            raw=previous.clone();
        }else if(type==6){
            Inflater d=new Inflater();
            try{
                d.setInput(record,1,record.length-1);raw=new byte[n];int at=0;
                while(!d.finished()&&at<n){int k=d.inflate(raw,at,n-at);if(k==0)break;at+=k;}
                if(at!=n||!d.finished()||d.getRemaining()!=0)throw new IOException("Invalid compressed block");
            }catch(DataFormatException x){throw new IOException("Damaged compressed block",x);}finally{d.end();}
        }else raw=decodeNative(record,off,n);
        if(raw.length!=n)throw new IOException("Projection length");
        remember(raw);return raw;
    }
    public static InputStream demo(final long seed,final long size){
        if(size<0)throw new IllegalArgumentException("size");
        return new InputStream(){
            long off=0;int at=0;byte[] buf=new byte[0];
            public int read()throws IOException{byte[] b=new byte[1];return read(b,0,1)<0?-1:b[0]&255;}
            public int read(byte[] b,int o,int n)throws IOException{
                if(b==null||o<0||n<0||o>b.length-n)throw new IndexOutOfBoundsException();
                if(n==0)return 0;if(off==size)return -1;
                if(at==buf.length){buf=generate(seed,off,(int)Math.min(BLOCK,size-off));at=0;}
                int k=Math.min(n,buf.length-at);System.arraycopy(buf,at,b,o,k);at+=k;off+=k;return k;
            }
        };
    }
}
