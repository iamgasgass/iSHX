// Linux harness: ./rswtest prog.wasm [args...]   (cwd = sandbox root)
#include "rsw_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <sys/socket.h>
static volatile int stop;
static void on_int(int s){(void)s; stop=1;}
static void *adv(void *c,const char *inst,const char *type,uint16_t port,const uint8_t *txt,uint16_t tl,char *e,size_t el){
  (void)c;(void)e;(void)el; fprintf(stderr,"[host] ADVERTISE instance=%s type=%s port=%u txt=",inst,type,port);
  for(uint16_t i=0;i<tl;){uint8_t l=txt[i++]; fprintf(stderr,"[%.*s]",l,txt+i); i+=l;} fprintf(stderr,"\n");
  return (void*)1;}
static void wd(void *c,void *h){(void)c;(void)h;fprintf(stderr,"[host] WITHDRAW\n");}
static void nt(void *c,const char *t,const char *b){(void)c;fprintf(stderr,"[host] NOTIFY %s | %s\n",t,b);}
static void cp(void *c,const char *t,size_t n){(void)c;fprintf(stderr,"[host] COPY %zu bytes\n",n);(void)t;}
static void ou(void *c,const char *u){(void)c;fprintf(stderr,"[host] OPENURL %s\n",u);}
static void fsc(void *c,char k,const char *a,const char *b,int d){(void)c;fprintf(stderr,"[host] FS %c %s%s%s%s\n",k,a,b?" -> ":"",b?b:"",d?" (dir)":"");}
static int bl(void *c,const char *t,uint32_t ms,char *o,size_t m,size_t *l){(void)c;(void)ms;(void)o;(void)m;*l=0;fprintf(stderr,"[host] BONJOUR %s\n",t);return 73;}
/* TLS for the tests: openssl s_client on one end of a socketpair (no
   certificate check: the test server's is self-signed). */
static int tls(void *c,const char *host,uint16_t port,int *e){
  (void)c; int sv[2]; if(socketpair(AF_UNIX,SOCK_STREAM,0,sv)){*e=29;return -1;}
  pid_t p=fork(); if(p<0){*e=29;return -1;}
  if(p==0){ dup2(sv[1],0); dup2(sv[1],1); int n=open("/dev/null",O_WRONLY); dup2(n,2); close(sv[0]);
    char hp[300]; snprintf(hp,sizeof hp,"%s:%u",host,port);
    execlp("openssl","openssl","s_client","-quiet","-connect",hp,"-servername",host,(char*)0); _exit(127);}
  close(sv[1]); fprintf(stderr,"[host] TLS %s:%u\n",host,port); return sv[0];}
int main(int argc,char**argv){
  signal(SIGINT,on_int); signal(SIGPIPE,SIG_IGN);
  FILE*f=fopen(argv[1],"rb"); fseek(f,0,SEEK_END); long n=ftell(f); rewind(f);
  uint8_t*b=malloc(n); fread(b,1,n,f); fclose(f);
  const char*env[]={"HOME=/","PWD=/","USER=mobile","TERM=xterm-256color"};
  rsw_host h={0,adv,wd,nt,cp,ou,tls,bl,fsc};
  rsw_options o={0}; o.wasm=b;o.wasm_len=n;o.argc=argc-1;o.argv=(const char*const*)argv+1;o.envc=4;o.envp=env;
  o.root_dirfd=open(".",O_RDONLY|O_DIRECTORY);o.in_fd=0;o.out_fd=1;o.err_fd=2;o.host=&h;o.abort_flag=&stop;
  o.stop_on_listen_port=61207;o.stop_message="\n[iSHX stop message]\n";
  char err[512]; int r=rsw_run(&o,err,sizeof err);
  fprintf(stderr,"exit=%d err=%s\n",r,err); return r<0?1:r;}
