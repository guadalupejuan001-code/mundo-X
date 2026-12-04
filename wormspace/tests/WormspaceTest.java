import com.mundox.wormspace.core.*;
import java.io.*;
import java.net.*;
import java.util.*;
import java.util.concurrent.*;
import java.security.*;

public final class WormspaceTest {
    private static void check(boolean ok,String msg){if(!ok)throw new AssertionError(msg);}
    private static Transfer.Report transfer(String name,byte[] original)throws Exception{
        byte[] secret=SecureChannel.randomToken();ByteArrayOutputStream received=new ByteArrayOutputStream();
        ExecutorService peer=Executors.newSingleThreadExecutor();
        try(ServerSocket server=new ServerSocket(0,1,InetAddress.getLoopbackAddress())){
            Future<Transfer.Report> future=peer.submit(()->{
                try(Socket s=server.accept();SecureChannel c=SecureChannel.open(s,secret,false)){
                    return Transfer.receive(c,(n,l)->{check(n.equals(name)&&l==original.length,"metadata");return received;},null);
                }
            });
            Transfer.Report a;
            try(Socket s=new Socket(InetAddress.getLoopbackAddress(),server.getLocalPort());SecureChannel c=SecureChannel.open(s,secret,true)){
                a=Transfer.send(c,new ByteArrayInputStream(original),name,original.length,null);
            }
            Transfer.Report b=future.get(30,TimeUnit.SECONDS);
            check(Arrays.equals(original,received.toByteArray()),"reconstruction differs");
            check(a.sha256.equals(b.sha256)&&a.sha256.equals(Transfer.hex(MessageDigest.getInstance("SHA-256").digest(original))),"hash");
            check(a.wireSent==b.wireReceived&&a.wireReceived==b.wireSent,"wire accounting");
            System.out.printf(Locale.ROOT,"TCP_VERIFIED %s original=%d records=%d wire=%d sha256=%s kinds=%s%n",name,a.original,a.recordBytes,a.wireTotal(),a.sha256,Arrays.toString(a.kinds));
            return a;
        }finally{peer.shutdownNow();}
    }
    private static void wrongToken()throws Exception{
        ExecutorService pool=Executors.newSingleThreadExecutor();
        try(ServerSocket server=new ServerSocket(0,1,InetAddress.getLoopbackAddress())){
            Future<Boolean> receiver=pool.submit(()->{
                try(Socket s=server.accept();SecureChannel c=SecureChannel.open(s,new byte[32],false)){return false;}catch(IOException e){return true;}
            });
            boolean rejected=false;
            try(Socket s=new Socket(InetAddress.getLoopbackAddress(),server.getLocalPort());SecureChannel c=SecureChannel.open(s,SecureChannel.randomToken(),true)){}
            catch(IOException e){rejected=true;}
            check(rejected&&receiver.get(5,TimeUnit.SECONDS),"wrong token accepted");
        }finally{pool.shutdownNow();}
    }
    private static void damagedEnd()throws Exception{
        ExecutorService pool=Executors.newSingleThreadExecutor();byte[] secret=SecureChannel.randomToken();
        try(ServerSocket server=new ServerSocket(0,1,InetAddress.getLoopbackAddress())){
            Future<Boolean> receiver=pool.submit(()->{
                try(Socket s=server.accept();SecureChannel c=SecureChannel.open(s,secret,false)){
                    Transfer.receive(c,(n,l)->new ByteArrayOutputStream(),null);return false;
                }catch(IOException e){return true;}
            });
            boolean noAck=false;
            try(Socket s=new Socket(InetAddress.getLoopbackAddress(),server.getLocalPort());SecureChannel c=SecureChannel.open(s,secret,true)){
                ByteArrayOutputStream m=new ByteArrayOutputStream();DataOutputStream d=new DataOutputStream(m);d.writeUTF("bad.bin");d.writeLong(1);d.writeInt(SeedCore.BLOCK);
                c.send(1,m.toByteArray());check(c.receive().type==2,"no ready");c.send(3,new byte[]{0,7});c.send(4,new byte[32]);
                try{c.receive();}catch(IOException e){noAck=true;}
            }
            check(noAck&&receiver.get(5,TimeUnit.SECONDS),"invalid SHA accepted");
        }finally{pool.shutdownNow();}
    }
    public static void main(String[] args)throws Exception{
        int block=SeedCore.BLOCK;int n=16*1024*1024;
        byte[] seeded=new byte[n];
        try(InputStream source=SeedCore.demo(0x574f524d53504143L,n)){new DataInputStream(source).readFully(seeded);check(source.read()==-1,"demo length");}
        Transfer.Report a=transfer("seeded.bin",seeded);
        check(a.kinds[4]==n/block&&a.wireTotal()<10000,"seeded transfer did not use seeds");
        byte[] fill=new byte[block*2+19];Arrays.fill(fill,(byte)73);check(transfer("fill.bin",fill).kinds[1]==3,"fill");
        byte[] periodic=new byte[block+31];byte[] p={1,9,3,7,4};for(int i=0;i<periodic.length;i++)periodic[i]=p[i%5];check(transfer("periodic.bin",periodic).kinds[2]>=1,"periodic");
        byte[] random=new byte[block*2+123];new Random(55).nextBytes(random);check(transfer("random.bin",random).kinds[0]==3,"literal fallback");
        byte[] repeated=new byte[block*3];System.arraycopy(random,0,repeated,0,block);System.arraycopy(random,0,repeated,block,block);System.arraycopy(random,0,repeated,2*block,block);check(transfer("repeated.bin",repeated).kinds[7]==2,"references");
        byte[] text=new byte[block];byte[] phrase="Wormspace: estado y reconstruccion autentica.\n".getBytes("UTF-8");for(int i=0;i<text.length;i++)text[i]=phrase[i%phrase.length];text[1234]^=1;transfer("sample.txt",text);
        byte[] delta=SeedCore.generate(123,0,block);for(int i=0;i<100;i++)delta[1000+i*13]^=17;check(transfer("exceptions.bin",delta).kinds[5]==1,"seed exceptions");
        transfer("empty.bin",new byte[0]);
        SeedCore core=new SeedCore();boolean rejected=false;try{core.decode(new byte[]{7,1},0,1);}catch(IOException e){rejected=true;}check(rejected,"out of bounds ref accepted");
        wrongToken();damagedEnd();
        System.out.println("WORMSPACE_TCP_PASS cases=8 wrong_token=rejected wrong_hash=rejected bad_reference=rejected");
    }
}
