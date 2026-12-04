package com.mundox.wormspace;
import android.app.*;
import android.content.*;
import android.database.Cursor;
import android.graphics.Color;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.*;
import android.provider.OpenableColumns;
import android.text.InputType;
import android.view.*;
import android.widget.*;
import com.mundox.wormspace.core.*;
import java.io.*;
import java.net.*;
import java.security.*;
import java.util.*;
import java.util.concurrent.*;

public final class MainActivity extends Activity {
    private static final int OPEN=101,SAVE=102;
    private static final int BG=0xff0d1524, SURFACE=0xff172439, FG=0xffedf3ff, MUTE=0xffaabbd3, ACCENT=0xff63e6d5;
    private final ExecutorService executor=Executors.newSingleThreadExecutor();
    private EditText invite;
    private TextView status,details,pairText;
    private Button receive,send,demo,copy,share,save,discard,cancel;
    private ProgressBar progress;
    private volatile boolean destroyed;
    private Operation active;
    private String currentInvite="",pendingSendInvite="";
    private File verified;
    private Transfer.Report verifiedReport;

    private static final class Operation {
        volatile boolean cancelled;
        private Socket socket;
        private ServerSocket server;
        synchronized void attach(Socket s)throws IOException{if(cancelled){s.close();throw new IOException("Cancelado");}socket=s;}
        synchronized void attach(ServerSocket s)throws IOException{if(cancelled){s.close();throw new IOException("Cancelado");}server=s;}
        synchronized void close(){
            if(server!=null)try{server.close();}catch(IOException ignored){}finally{server=null;}
            if(socket!=null)try{socket.close();}catch(IOException ignored){}finally{socket=null;}
        }
        synchronized void cancel(){cancelled=true;close();}
        void check()throws IOException{if(cancelled||Thread.currentThread().isInterrupted())throw new IOException("Cancelado");}
    }
    private interface Work {void run(Operation op)throws Exception;}
    private int dp(float n){return (int)(getResources().getDisplayMetrics().density*n+0.5f);}
    private TextView label(String s,int size,int color){
        TextView t=new TextView(this);t.setText(s);t.setTextSize(size);t.setTextColor(color);return t;
    }
    private Button button(String s,Runnable click){
        Button b=new Button(this);b.setAllCaps(false);b.setText(s);b.setTextColor(FG);
        b.setOnClickListener(v->click.run());return b;
    }
    private LinearLayout section(LinearLayout parent){
        LinearLayout l=new LinearLayout(this);l.setOrientation(LinearLayout.VERTICAL);l.setBackgroundColor(SURFACE);l.setPadding(dp(16),dp(12),dp(16),dp(12));
        LinearLayout.LayoutParams p=new LinearLayout.LayoutParams(-1,-2);p.topMargin=dp(14);parent.addView(l,p);return l;
    }
    private void add(LinearLayout parent,View v){parent.addView(v,new LinearLayout.LayoutParams(-1,-2));}
    @Override public void onCreate(Bundle saved){
        super.onCreate(saved);getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        getWindow().setStatusBarColor(BG);getWindow().setNavigationBarColor(BG);
        ScrollView scroll=new ScrollView(this);scroll.setFillViewport(true);scroll.setBackgroundColor(BG);
        LinearLayout root=new LinearLayout(this);root.setOrientation(LinearLayout.VERTICAL);root.setPadding(dp(20),dp(28),dp(20),dp(20));
        scroll.addView(root);setContentView(scroll);
        TextView name=label("Wormspace",32,FG);name.setTypeface(Typeface.DEFAULT,Typeface.BOLD);add(root,name);
        add(root,label("MUNDO X  /  TRANSFERENCIA POR ESTADOS  /  0.1",11,ACCENT));
        add(root,label("Dos dispositivos. Una regla común. El mismo archivo.",15,MUTE));

        LinearLayout rx=section(root);
        add(rx,label("01 · Recibir",20,FG));
        add(rx,label("Conecta los dos teléfonos al mismo Wi-Fi o hotspot. Crea una invitación privada de un solo uso.",14,MUTE));
        receive=button("Crear invitación",this::chooseAddress);add(rx,receive);
        pairText=label("",12,ACCENT);pairText.setTextIsSelectable(true);pairText.setTypeface(Typeface.MONOSPACE);add(rx,pairText);
        copy=button("Copiar invitación",()->{
            if(currentInvite.isEmpty())return;
            ClipboardManager c=(ClipboardManager)getSystemService(CLIPBOARD_SERVICE);
            c.setPrimaryClip(ClipData.newPlainText("Invitación privada Wormspace",currentInvite));
            Toast.makeText(this,"Invitación copiada. No la publiques.",Toast.LENGTH_SHORT).show();
        });add(rx,copy);
        share=button("Compartir invitación",()->{
            if(currentInvite.isEmpty())return;
            Intent i=new Intent(Intent.ACTION_SEND);i.setType("text/plain");i.putExtra(Intent.EXTRA_TEXT,currentInvite);
            startActivity(Intent.createChooser(i,"Compartir en privado con el otro dispositivo"));
        });add(rx,share);

        LinearLayout tx=section(root);add(tx,label("02 · Enviar",20,FG));
        invite=new EditText(this);invite.setTextColor(FG);invite.setHintTextColor(MUTE);
        invite.setInputType(InputType.TYPE_CLASS_TEXT|InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);invite.setSingleLine(false);
        invite.setHint("Pega la invitación WSP1 del receptor");add(tx,invite);
        send=button("Elegir archivo y enviar",this::pickFile);add(tx,send);
        demo=button("Enviar prueba por semilla · 16 MiB",()->{
            try{
                Invitation i=Invitation.parse(invite.getText().toString());
                begin("Conectando con el receptor…",op->{
                    try(InputStream source=SeedCore.demo(0x574f524d53504143L,16L*1024*1024)){
                        sendFile(op,i,source,"wormspace-semilla-16MiB.bin",16L*1024*1024);
                    }
                });
            }catch(IOException e){show(e.getMessage());}
        });add(tx,demo);

        LinearLayout result=section(root);
        add(result,label("03 · Estado y materialización",20,FG));
        status=label("Listo",15,ACCENT);add(result,status);
        progress=new ProgressBar(this,null,android.R.attr.progressBarStyleHorizontal);progress.setMax(1000);add(result,progress);
        details=label("El receptor verifica SHA-256 antes de permitir guardar.",14,MUTE);details.setTextIsSelectable(true);add(result,details);
        cancel=button("Cancelar operación",()->{Operation op=active;if(op!=null){op.cancel();show("Cancelando…");}});add(result,cancel);
        save=button("Guardar archivo verificado",this::pickDestination);add(result,save);
        discard=button("Descartar copia temporal",()->{
            new AlertDialog.Builder(this).setTitle("Descartar archivo recibido").setMessage("Se eliminará solo la copia temporal de Wormspace.")
              .setPositiveButton("Descartar",(d,w)->{deleteVerified();show("Copia temporal descartada");refresh();})
              .setNegativeButton("Cancelar",null).show();
        });add(result,discard);
        add(root,label("Canal local TCP cifrado. Sin nube, sin cuenta, sin acceso global a archivos. La semilla es una regla reproducible; los bytes desconocidos se envían como excepciones o datos literales. Mantén esta pantalla abierta.",12,MUTE));
        refresh();
    }
    private void show(String s){status.setText(s==null?"Error":s);}
    private void refresh(){
        boolean idle=active==null;
        receive.setEnabled(idle&&verified==null);send.setEnabled(idle);demo.setEnabled(idle);
        cancel.setEnabled(!idle);save.setEnabled(idle&&verified!=null);discard.setEnabled(idle&&verified!=null);
        copy.setEnabled(!currentInvite.isEmpty());share.setEnabled(!currentInvite.isEmpty());
        pairText.setText(currentInvite.isEmpty()?"":currentInvite);
    }
    private void post(Operation op,Runnable r){runOnUiThread(()->{if(!destroyed&&active==op)r.run();});}
    private void begin(String message,Work work){
        if(active!=null||destroyed)return;
        Operation op=new Operation();active=op;progress.setProgress(0);details.setText("");show(message);refresh();
        executor.execute(()->{
            try{work.run(op);}
            catch(Exception|LinkageError e){post(op,()->show(op.cancelled?"Operación cancelada":"Error: "+e.getMessage()));}
            finally{op.close();post(op,()->{active=null;currentInvite="";refresh();});}
        });
    }
    private Transfer.Progress tracker(Operation op,String phase){
        return new Transfer.Progress(){
            long last=0;
            public void update(long done,long total){
                long now=System.nanoTime();
                if(now-last<200000000L&&done!=total)return;last=now;
                post(op,()->{progress.setProgress(total==0?1000:(int)Math.min(1000,1000.0*done/total));show(phase+" · "+done+" / "+total+" B");});
            }
        };
    }
    private List<InetAddress> localAddresses()throws SocketException{
        List<InetAddress> result=new ArrayList<>();Enumeration<NetworkInterface> en=NetworkInterface.getNetworkInterfaces();
        if(en==null)return result;
        while(en.hasMoreElements()){
            NetworkInterface f=en.nextElement();if(!f.isUp()||f.isLoopback())continue;
            Enumeration<InetAddress> addresses=f.getInetAddresses();
            while(addresses.hasMoreElements()){InetAddress a=addresses.nextElement();if(a instanceof Inet4Address&&(a.isSiteLocalAddress()||a.isLinkLocalAddress()))result.add(a);}
        }
        return result;
    }
    private void chooseAddress(){
        if(active!=null||verified!=null)return;
        try{
            List<InetAddress> addresses=localAddresses();if(addresses.isEmpty()){show("No se encontró una red IPv4 privada. Activa Wi-Fi o hotspot.");return;}
            String[] labels=new String[addresses.size()];for(int i=0;i<labels.length;i++)labels[i]=addresses.get(i).getHostAddress();
            if(labels.length==1)receiveAt(addresses.get(0));
            else new AlertDialog.Builder(this).setTitle("Dirección de la red compartida").setItems(labels,(d,w)->receiveAt(addresses.get(w))).show();
        }catch(SocketException e){show("Error de red: "+e.getMessage());}
    }
    private void receiveAt(InetAddress address){
        begin("Creando receptor…",op->{
            byte[] token=SecureChannel.randomToken();ServerSocket server=new ServerSocket();op.attach(server);
            server.bind(new InetSocketAddress(address,0),1);server.setSoTimeout(180000);
            String value="WSP1:"+address.getHostAddress()+":"+server.getLocalPort()+":"+Transfer.hex(token);
            post(op,()->{currentInvite=value;show("Esperando conexión · invitación válida 3 min");refresh();});
            File[] stage={null};boolean accepted=false;
            try{
                Socket s=server.accept();op.attach(s);server.close();op.check();
                post(op,()->{currentInvite="";show("Autenticando conexión…");refresh();});
                try(SecureChannel channel=SecureChannel.open(s,token,false)){
                    Transfer.Report r=Transfer.receive(channel,(filename,length)->{
                        op.check();File dir=getCacheDir();
                        if(dir.getUsableSpace()<length+16L*1024*1024)throw new IOException("Espacio insuficiente para reconstruir");
                        stage[0]=File.createTempFile("wormspace-incoming-",".part",dir);
                        final FileOutputStream file=new FileOutputStream(stage[0]);
                        return new BufferedOutputStream(file,256*1024){
                            @Override public void close()throws IOException{
                                try{flush();file.getFD().sync();}finally{super.close();}
                            }
                        };
                    },tracker(op,"Materializando"));
                    final File ready=stage[0];op.check();
                    if(ready==null||ready.length()!=r.original)throw new IOException("Longitud temporal incorrecta");
                    runOnUiThread(()->{
                        if(destroyed||active!=op||op.cancelled){ready.delete();return;}
                        verified=ready;verifiedReport=r;progress.setProgress(1000);show("Recibido y verificado · listo para guardar");details.setText(r.summary());refresh();
                    });
                    accepted=true;
                }
            }finally{if(!accepted&&stage[0]!=null)stage[0].delete();Arrays.fill(token,(byte)0);}
        });
    }
    private static final class Invitation {
        final InetAddress address;final int port;final byte[] token;
        Invitation(InetAddress a,int p,byte[] t){address=a;port=p;token=t;}
        static Invitation parse(String input)throws IOException{
            String[] parts=input.trim().split(":",-1);if(parts.length!=4||!parts[0].equals("WSP1"))throw new IOException("Pega la invitación completa del receptor.");
            String[] octets=parts[1].split("\\.",-1);if(octets.length!=4)throw new IOException("Solo IPv4 local en esta versión");
            byte[] address=new byte[4];int port;
            try{
                for(int i=0;i<4;i++){if(!octets[i].matches("[0-9]{1,3}"))throw new NumberFormatException();int v=Integer.parseInt(octets[i]);if(v>255)throw new NumberFormatException();address[i]=(byte)v;}
                port=Integer.parseInt(parts[2]);if(port<1||port>65535)throw new NumberFormatException();
            }catch(NumberFormatException e){throw new IOException("Dirección o puerto inválidos");}
            InetAddress a=InetAddress.getByAddress(address);
            if(!(a.isSiteLocalAddress()||a.isLinkLocalAddress()))throw new IOException("La invitación debe apuntar a una dirección privada.");
            return new Invitation(a,port,Transfer.tokenFromHex(parts[3]));
        }
    }
    private void pickFile(){
        if(active!=null)return;
        try{Invitation.parse(invite.getText().toString());pendingSendInvite=invite.getText().toString();}
        catch(IOException e){show(e.getMessage());return;}
        Intent i=new Intent(Intent.ACTION_OPEN_DOCUMENT);i.addCategory(Intent.CATEGORY_OPENABLE);i.setType("*/*");
        i.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);startActivityForResult(i,OPEN);
    }
    private void sendFile(Operation op,Invitation i,InputStream source,String name,long size)throws IOException{
        if(source==null)throw new IOException("No se pudo abrir el archivo");
        Socket socket=new Socket();op.attach(socket);op.check();socket.connect(new InetSocketAddress(i.address,i.port),15000);
        try(SecureChannel c=SecureChannel.open(socket,i.token,true)){
            Transfer.Report r=Transfer.send(c,source,name,size,tracker(op,"Enviando reglas y datos"));
            post(op,()->{progress.setProgress(1000);show("El receptor confirmó SHA-256");details.setText(r.summary());invite.setText("");});
        }finally{Arrays.fill(i.token,(byte)0);}
    }
    private void pickDestination(){
        if(active!=null||verified==null)return;
        Intent i=new Intent(Intent.ACTION_CREATE_DOCUMENT);i.setType("application/octet-stream");i.addCategory(Intent.CATEGORY_OPENABLE);
        i.putExtra(Intent.EXTRA_TITLE,verifiedReport.name);i.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION|Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
        startActivityForResult(i,SAVE);
    }
    @Override protected void onActivityResult(int request,int result,Intent data){
        super.onActivityResult(request,result,data);
        if(result!=RESULT_OK||data==null||data.getData()==null||active!=null)return;
        Uri uri=data.getData();
        if(request==OPEN){
            String pairing=pendingSendInvite;pendingSendInvite="";
            try{Invitation i=Invitation.parse(pairing);begin("Abriendo archivo…",op->{
                String name="archivo.bin";long size=-1;
                try(Cursor c=getContentResolver().query(uri,new String[]{OpenableColumns.DISPLAY_NAME,OpenableColumns.SIZE},null,null,null)){
                    if(c!=null&&c.moveToFirst()){
                        if(!c.isNull(0))name=c.getString(0);if(!c.isNull(1))size=c.getLong(1);
                    }
                }
                if(size<0||size>Transfer.MAX_FILE)throw new IOException("Se necesita un archivo con tamaño conocido de hasta 64 GiB.");
                try(InputStream source=getContentResolver().openInputStream(uri)){sendFile(op,i,source,name,size);}
            });}catch(IOException e){show(e.getMessage());}
        }else if(request==SAVE&&verified!=null){
            final File file=verified;final Transfer.Report report=verifiedReport;
            begin("Guardando…",op->{
                try(InputStream source=new FileInputStream(file);OutputStream dest=getContentResolver().openOutputStream(uri,"w")){
                    if(dest==null)throw new IOException("No se pudo abrir el destino");
                    byte[] b=new byte[256*1024];long count=0;Transfer.Progress p=tracker(op,"Guardando");int n;
                    while((n=source.read(b))!=-1){op.check();dest.write(b,0,n);count+=n;p.update(count,report.original);}
                }
                MessageDigest sha=MessageDigest.getInstance("SHA-256");long size=0;
                try(InputStream check=getContentResolver().openInputStream(uri)){
                    if(check==null)throw new IOException("No se pudo verificar el documento guardado");
                    byte[] b=new byte[256*1024];int n;while((n=check.read(b))!=-1){op.check();sha.update(b,0,n);size+=n;}
                }
                if(size!=report.original||!Transfer.hex(sha.digest()).equals(report.sha256))throw new IOException("El archivo exportado no coincide. Conservamos la copia temporal.");
                post(op,()->{deleteVerified();progress.setProgress(1000);show("Guardado y verificado byte por byte");details.setText(report.summary());refresh();});
            });
        }
    }
    private void deleteVerified(){if(verified!=null)verified.delete();verified=null;verifiedReport=null;}
    @Override protected void onDestroy(){
        destroyed=true;if(active!=null)active.cancel();executor.shutdownNow();deleteVerified();super.onDestroy();
    }
}
