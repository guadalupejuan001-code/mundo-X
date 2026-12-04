package com.mundox.wormspace.core;
import java.io.*;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.security.*;
import java.util.*;
import javax.crypto.*;
import javax.crypto.spec.*;

/** High-entropy, single-use pairing secret; authenticated encrypted TCP frames. */
public final class SecureChannel implements Closeable {
    private static final byte[] MAGIC={'W','O','R','M','S','P','0','1'};
    public static final int MAX_FRAME=SeedCore.BLOCK+1024;
    private static final SecureRandom RNG=new SecureRandom();
    private final Socket socket;
    private final CountIn cin;
    private final CountOut cout;
    private final DataInputStream in;
    private final DataOutputStream out;
    private SecretKeySpec tx,rx;
    private long sendSeq,recvSeq;
    private SecureChannel(Socket s)throws IOException{
        socket=s;s.setSoTimeout(120000);s.setTcpNoDelay(true);
        cin=new CountIn(s.getInputStream());cout=new CountOut(s.getOutputStream());
        in=new DataInputStream(new BufferedInputStream(cin,65536));
        out=new DataOutputStream(new BufferedOutputStream(cout,65536));
    }
    public static byte[] randomToken(){byte[] b=new byte[32];RNG.nextBytes(b);return b;}
    private static byte[] hmac(byte[] key,String label,byte[] a,byte[] b)throws GeneralSecurityException{
        Mac m=Mac.getInstance("HmacSHA256");m.init(new SecretKeySpec(key,"HmacSHA256"));
        m.update(MAGIC);m.update(label.getBytes(StandardCharsets.US_ASCII));m.update((byte)0);m.update(a);m.update(b);return m.doFinal();
    }
    private byte[] readBytes(int n)throws IOException{byte[] b=new byte[n];in.readFully(b);return b;}
    private void init(byte[] key,boolean client)throws IOException,GeneralSecurityException{
        if(key==null||key.length!=32)throw new IOException("Invalid pairing secret");
        byte[] c,s;
        if(client){
            c=randomToken();out.write(MAGIC);out.write(c);out.flush();
            s=readBytes(32);byte[] proof=readBytes(32);
            if(!MessageDigest.isEqual(proof,hmac(key,"server-proof",c,s)))throw new IOException("Receptor no autenticado");
            out.write(hmac(key,"client-proof",c,s));out.flush();
        }else{
            if(!Arrays.equals(MAGIC,readBytes(MAGIC.length)))throw new IOException("Incompatible protocol");
            c=readBytes(32);s=randomToken();
            out.write(s);out.write(hmac(key,"server-proof",c,s));out.flush();
            if(!MessageDigest.isEqual(readBytes(32),hmac(key,"client-proof",c,s)))throw new IOException("Invitación incorrecta");
        }
        SecretKeySpec a=new SecretKeySpec(hmac(key,"c2s-key",c,s),"AES");
        SecretKeySpec b=new SecretKeySpec(hmac(key,"s2c-key",c,s),"AES");
        tx=client?a:b;rx=client?b:a;
        // Confirm the client proof before either peer accepts file metadata.
        if(client){Frame f=receive();if(f.type!=0||f.payload.length!=0)throw new IOException("Invalid handshake ack");}
        else send(0,new byte[0]);
    }
    public static SecureChannel open(Socket s,byte[] token,boolean client)throws IOException{
        try{SecureChannel c=new SecureChannel(s);c.init(token,client);return c;}
        catch(GeneralSecurityException|IOException|RuntimeException x){try{s.close();}catch(IOException ignored){}throw new IOException("Conexión segura: "+x.getMessage(),x);}
    }
    private static byte[] nonce(long counter){return ByteBuffer.allocate(12).putInt(0x57535031).putLong(counter).array();}
    private static Cipher cipher(int mode,SecretKeySpec key,long seq,int length)throws GeneralSecurityException{
        if(seq<0||seq==Long.MAX_VALUE)throw new GeneralSecurityException("Counter exhausted");
        Cipher c=Cipher.getInstance("AES/GCM/NoPadding");
        c.init(mode,key,new GCMParameterSpec(128,nonce(seq)));
        c.updateAAD(ByteBuffer.allocate(20).put(MAGIC).putLong(seq).putInt(length).array());return c;
    }
    public void send(int type,byte[] payload)throws IOException{
        if(type<0||type>255||payload.length>MAX_FRAME-17)throw new IOException("Frame size");
        byte[] clear=new byte[1+payload.length];clear[0]=(byte)type;System.arraycopy(payload,0,clear,1,payload.length);
        try{
            int n=clear.length+16;byte[] sealed=cipher(Cipher.ENCRYPT_MODE,tx,sendSeq,n).doFinal(clear);
            out.writeInt(sealed.length);out.write(sealed);out.flush();sendSeq++;
        }catch(GeneralSecurityException x){throw new IOException("Encryption failure",x);}
    }
    public static final class Frame {
        public final int type;public final byte[] payload;
        Frame(int t,byte[] p){type=t;payload=p;}
    }
    public Frame receive()throws IOException{
        int n=in.readInt();if(n<17||n>MAX_FRAME)throw new IOException("Frame out of bounds");
        byte[] sealed=readBytes(n);
        try{
            byte[] clear=cipher(Cipher.DECRYPT_MODE,rx,recvSeq,n).doFinal(sealed);recvSeq++;
            return new Frame(clear[0]&255,Arrays.copyOfRange(clear,1,clear.length));
        }catch(GeneralSecurityException x){throw new IOException("Trama no autenticada",x);}
    }
    public long bytesSent(){return cout.count;}
    public long bytesReceived(){return cin.count;}
    @Override public void close()throws IOException{socket.close();}
    private static final class CountIn extends FilterInputStream{
        long count;CountIn(InputStream i){super(i);}
        @Override public int read()throws IOException{int v=in.read();if(v>=0)count++;return v;}
        @Override public int read(byte[] b,int o,int n)throws IOException{int k=in.read(b,o,n);if(k>0)count+=k;return k;}
    }
    private static final class CountOut extends FilterOutputStream{
        long count;CountOut(OutputStream o){super(o);}
        @Override public void write(int x)throws IOException{out.write(x);count++;}
        @Override public void write(byte[] b,int o,int n)throws IOException{out.write(b,o,n);count+=n;}
    }
}
