package com.mundox.wormspace.core;
import java.io.*;
import java.security.*;
import java.util.*;

public final class Transfer {
    private Transfer(){}
    public static final long MAX_FILE=64L*1024*1024*1024;
    private static final int META=1,READY=2,DATA=3,END=4,ACK=5;
    public interface Progress{void update(long done,long total);}
    public interface Target{OutputStream open(String name,long length)throws IOException;}
    public static final class Report{
        public final String name,sha256;
        public final long original,recordBytes,wireSent,wireReceived,elapsedNs;
        public final long[] kinds;
        Report(String n,byte[] hash,long o,long r,SecureChannel c,long elapsed,long[] k){
            name=n;sha256=hex(hash);original=o;recordBytes=r;wireSent=c.bytesSent();wireReceived=c.bytesReceived();elapsedNs=elapsed;kinds=k.clone();
        }
        public long wireTotal(){return wireSent+wireReceived;}
        public String summary(){
            String[] labels={"literal","constante","patrón","afín","semilla 64-bit","regla + excepciones","zlib","referencia"};
            StringBuilder b=new StringBuilder();
            b.append(name).append("\nSHA-256: ").append(sha256).append("\nOriginal: ").append(original).append(" B\nRegistros: ").append(recordBytes)
             .append(" B\nCanal (ida + vuelta): ").append(wireTotal()).append(" B\n");
            if(original>0&&wireTotal()>0)b.append(String.format(Locale.ROOT,"Factor real: %.2fx\n",original/(double)wireTotal()));
            b.append(String.format(Locale.ROOT,"Duración: %.3f s\n",elapsedNs/1e9));
            for(int i=0;i<kinds.length;i++)if(kinds[i]>0)b.append(labels[i]).append(": ").append(kinds[i]).append(" bloques\n");
            return b.toString();
        }
    }
    public static String hex(byte[] b){
        char[] h="0123456789abcdef".toCharArray();StringBuilder s=new StringBuilder(b.length*2);
        for(byte x:b)s.append(h[(x&255)>>>4]).append(h[x&15]);return s.toString();
    }
    public static byte[] tokenFromHex(String s)throws IOException{
        if(s.length()!=64)throw new IOException("Invitación inválida");
        byte[] b=new byte[32];for(int i=0;i<32;i++){
            int a=Character.digit(s.charAt(2*i),16),c=Character.digit(s.charAt(2*i+1),16);
            if(a<0||c<0)throw new IOException("Invitación inválida");b[i]=(byte)((a<<4)|c);
        }return b;
    }
    private static MessageDigest digest(){try{return MessageDigest.getInstance("SHA-256");}catch(NoSuchAlgorithmException x){throw new AssertionError(x);}}
    private static void bounds(long n)throws IOException{if(n<0||n>MAX_FILE)throw new IOException("Tamaño desconocido o mayor de 64 GiB");}
    public static String safeName(String s){
        if(s==null)return "archivo.bin";s=s.replace('\\','/');s=s.substring(s.lastIndexOf('/')+1).replaceAll("[\\x00-\\x1f<>:\"|?*]","_").trim();
        if(s.isEmpty()||s.equals(".")||s.equals(".."))s="archivo.bin";
        return s.length()>180?s.substring(0,180):s;
    }
    private static SecureChannel.Frame expect(SecureChannel c,int kind)throws IOException{
        SecureChannel.Frame f=c.receive();if(f.type!=kind)throw new IOException("Unexpected frame "+f.type);return f;
    }
    public static Report send(SecureChannel channel,InputStream input,String filename,long size,Progress progress)throws IOException{
        bounds(size);long started=System.nanoTime();String name=safeName(filename);
        ByteArrayOutputStream m=new ByteArrayOutputStream();DataOutputStream meta=new DataOutputStream(m);
        meta.writeUTF(name);meta.writeLong(size);meta.writeInt(SeedCore.BLOCK);meta.flush();
        channel.send(META,m.toByteArray());if(expect(channel,READY).payload.length!=0)throw new IOException("Invalid READY");
        SeedCore codec=new SeedCore();MessageDigest sha=digest();DataInputStream src=new DataInputStream(input);
        long done=0,records=0;long[] kinds=new long[8];
        while(done<size){
            byte[] raw=new byte[(int)Math.min(SeedCore.BLOCK,size-done)];src.readFully(raw);sha.update(raw);
            byte[] encoded=codec.encode(raw,done);kinds[encoded[0]&255]++;records+=encoded.length;
            channel.send(DATA,encoded);done+=raw.length;if(progress!=null)progress.update(done,size);
        }
        if(src.read()!=-1)throw new IOException("El archivo cambió durante la transferencia");
        byte[] hash=sha.digest();channel.send(END,hash);
        if(!MessageDigest.isEqual(hash,expect(channel,ACK).payload))throw new IOException("Confirmación SHA-256 incorrecta");
        return new Report(name,hash,size,records,channel,System.nanoTime()-started,kinds);
    }
    public static Report receive(SecureChannel channel,Target target,Progress progress)throws IOException{
        long started=System.nanoTime();byte[] m=expect(channel,META).payload;if(m.length>1024)throw new IOException("Metadata limit");
        DataInputStream meta=new DataInputStream(new ByteArrayInputStream(m));String name=safeName(meta.readUTF());long size=meta.readLong();bounds(size);
        if(meta.readInt()!=SeedCore.BLOCK||meta.read()!=-1)throw new IOException("Invalid generator contract");
        MessageDigest sha=digest();SeedCore codec=new SeedCore();long done=0,records=0;long[] kinds=new long[8];byte[] hash;
        // Target is a private staging file on Android. A failed transfer is
        // never published to the public document selected by the user.
        try(OutputStream out=target.open(name,size)){
            channel.send(READY,new byte[0]);
            while(done<size){
                byte[] encoded=expect(channel,DATA).payload;byte[] raw=codec.decode(encoded,done,(int)Math.min(SeedCore.BLOCK,size-done));
                kinds[encoded[0]&255]++;records+=encoded.length;out.write(raw);sha.update(raw);done+=raw.length;
                if(progress!=null)progress.update(done,size);
            }
            hash=sha.digest();if(!MessageDigest.isEqual(hash,expect(channel,END).payload))throw new IOException("SHA-256 no coincide");
            out.flush();
        }
        channel.send(ACK,hash);
        return new Report(name,hash,size,records,channel,System.nanoTime()-started,kinds);
    }
}
