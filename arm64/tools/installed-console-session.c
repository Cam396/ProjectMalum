/* Snapshot-only lab helper: acquire a real controlling terminal for diagnostics. */
extern int fork(void), waitpid(int,int*,int),setsid(void),open(const char*,int,...);
extern int ioctl(int,unsigned long,...),tcsetpgrp(int,int),getpgrp(void),dup2(int,int);
extern int execl(const char*,const char*,...),printf(const char*,...);
extern __attribute__((noreturn)) void _exit(int);
int main(void){
 int p=fork(),status=0;
 if(p<0)return 1;
 if(p>0){waitpid(p,&status,0);return status?1:0;}
 if(setsid()<0){printf("RVN_CONSOLE setsid failed\n");_exit(2);}
 int fd=open("/dev/console",2);
 if(fd<0||ioctl(fd,0x20007461UL,0)<0||tcsetpgrp(fd,getpgrp())<0){
  printf("RVN_CONSOLE controlling terminal failed\n");_exit(3);
 }
 for(int i=0;i<3;i++)if(dup2(fd,i)<0)_exit(4);
 printf("RVN_CONSOLE session ready\n");
 execl("/bin/bash","bash","--noprofile","--norc","-i",(char*)0);
 _exit(5);
}
