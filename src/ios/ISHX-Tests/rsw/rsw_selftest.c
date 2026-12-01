// Built into rsw_selftest.wasm with:
//   clang --target=wasm32 -nostdlib -O2 -Wl,--no-entry -Wl,--export=_start \
//     -Wl,--export-memory=memory -Wl,--allow-undefined -o rsw_selftest.wasm rsw_selftest.c
// Freestanding WASI + rootshell_socket test program (no libc).
typedef unsigned int u32; typedef unsigned long long u64;
#define IMP(m,n) __attribute__((import_module(m), import_name(n)))
IMP("wasi_snapshot_preview1","fd_write") int fd_write(int,const void*,int,u32*);
IMP("wasi_snapshot_preview1","proc_exit") void proc_exit(int);
IMP("wasi_snapshot_preview1","path_open") int path_open(int,int,const char*,int,int,u64,u64,int,u32*);
IMP("wasi_snapshot_preview1","fd_close") int fd_close(int);
IMP("wasi_snapshot_preview1","fd_read") int fd_read(int,const void*,int,u32*);
IMP("wasi_snapshot_preview1","fd_prestat_get") int fd_prestat_get(int,void*);
IMP("rootshell_socket","rootshell_socket_socket") int rs_socket(int,int,int*);
IMP("rootshell_socket","rootshell_socket_bind") int rs_bind(int,const void*,int);
IMP("rootshell_socket","rootshell_socket_listen") int rs_listen(int,int);
IMP("rootshell_socket","rootshell_socket_tls_connect_host") int rs_tls(int,const char*,int,int);
IMP("rootshell_socket","rootshell_socket_send") int rs_send(int,const void*,int,u32*);
IMP("rootshell_socket","rootshell_socket_recv") int rs_recv(int,void*,int,u32*);
IMP("env","rootshell_socket_bonjour_lookup") int rs_bonjour(const char*,int,int,char*,int,u32*);
IMP("env","rootshell_socket_set_recv_timeout") int rs_timeout(int,int);
IMP("wasi_snapshot_preview1","path_create_directory") int path_mkdir(int,const char*,int);
IMP("wasi_snapshot_preview1","path_rename") int path_rename(int,const char*,int,int,const char*,int);
IMP("wasi_snapshot_preview1","path_unlink_file") int path_unlink(int,const char*,int);
IMP("wasi_snapshot_preview1","environ_sizes_get") int env_sizes(u32*,u32*);
static int len(const char*s){int n=0;while(s[n])n++;return n;}
static void out(int fd,const char*s){struct{const char*b;int l;}io={s,len(s)};u32 n;fd_write(fd,&io,1,&n);}
static void num(int v){char b[12];int i=11;b[i]=0;if(!v)b[--i]='0';while(v){b[--i]='0'+v%10;v/=10;}out(1,b+i);}
#ifndef TLSPORT
#define TLSPORT 48443
#endif
void _start(void){
  out(1,"plain \x1b[1mbold\x1b[0m \x1b]777;notify;Title here;Body 123\x07" "after\n");
  out(1,"\x1b]52;c;aGVsbG8=\x07" "\x1b]0;window title\x07" "ok\n");
  u32 fd; int e=path_open(3,0,"sub/../note.txt",15,1|8,(1ull<<6)|(1ull<<1),0,0,&fd); out(1,"open="); num(e); out(1,"\n");
  if(!e){out(fd,"written by wasm\n"); fd_close(fd);}
  e=path_open(3,0,"../escape.txt",13,1,(1ull<<6),0,0,&fd); out(1,"escape="); num(e); out(1,"\n");
  e=path_open(3,0,"/note.txt",9,0,(1ull<<1),0,0,&fd); out(1,"abs="); num(e); out(1,"\n");
  if(!e){char buf[64]; struct{char*b;int l;}io={buf,63}; u32 n; fd_read(fd,&io,1,&n); buf[n]=0; out(1,buf);}
  /* iLoader X for rootshell's needs */
  out(1,"\x1b]1337;OpenURL=:aHR0cDovLzEyNy4wLjAuMTo0NjUxMC8=\x07");      /* http://127.0.0.1:46510/ */
  out(1,"\x1b]1337;OpenURL=:ZmlsZTovLy9ldGMvcGFzc3dk\x07");              /* file:///etc/passwd: refused */
  out(1,"timeout(-1)="); num(rs_timeout(-1,1)); out(1,"\n");
  { char b[256]; u32 l=0; out(1,"bonjour="); num(rs_bonjour("_remotepairing._tcp",19,500,b,256,&l)); out(1,"\n"); }
  out(1,"mkdir="); num(path_mkdir(3,".iloaderx",9)); out(1,"\n");
  { u32 f; path_open(3,0,".iloaderx/live",14,1|8,(1ull<<6),0,0,&f); out(f,"1"); fd_close(f); }
  out(1,"rename="); num(path_rename(3,".iloaderx/live",14,3,".iloaderx/live2",15)); out(1,"\n");
  out(1,"unlink="); num(path_unlink(3,".iloaderx/live2",15)); out(1,"\n");
  { int t; rs_socket(2,1,&t); int e=rs_tls(t,"localhost",9,TLSPORT); out(1,"tls="); num(e); out(1,"\n");
    if(!e){ u32 n; rs_send(t,"ping\n",5,&n); char b[64]; u32 r=0; rs_recv(t,b,63,&r); b[r]=0; out(1,"tls-reply="); out(1,b); } }
  char ps[8]; out(1,"prestat4="); num(fd_prestat_get(4,ps)); out(1,"\n");
  int s; rs_socket(2,1,&s); unsigned char a[16]={2,0,0xEF,0x17,0,0,0,0}; /* port 61207 */
  out(1,"bind="); num(rs_bind(s,a,16)); out(1,"\n");
  rs_listen(s,4);
  out(1,"NOT REACHED\n"); proc_exit(3);
}
