static long sys_write(long fd, const void *buf, long n) {
    register long x8 __asm__("x8") = 64; register long x0 __asm__("x0") = fd;
    register const void *x1 __asm__("x1") = buf; register long x2 __asm__("x2") = n;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory"); return x0;
}
static void sys_exit(long c){register long x8 __asm__("x8")=93;register long x0 __asm__("x0")=c;
    __asm__ volatile("svc 0" :: "r"(x0),"r"(x8) : "memory"); for(;;){}}
static void puts_(const char*s){long n=0;while(s[n])n++;sys_write(1,s,n);}
static void putx(unsigned long v){char b[20];int i=20;if(!v){puts_("0");return;}
    while(v){int d=v&0xF;b[--i]=d<10?'0'+d:'a'+d-10;v>>=4;} sys_write(1,b+i,20-i);}
#define N 624
#define M 397
static unsigned long mt[N];
static void seed(unsigned long s){ mt[0]=s; for(unsigned long i=1;i<N;i++) mt[i]=(1812433253UL*(mt[i-1]^(mt[i-1]>>30))+i)&0xFFFFFFFFUL; }
static void twist4(void){
    /* the shape _random compiles: four at a time, an upper/lower join, a shift, and a conditional xor */
    for (int i = 0; i < 4; i++) {
        unsigned long y = (mt[i] & 0x80000000UL) | (mt[i+1] & 0x7fffffffUL);
        mt[i] = mt[i+M] ^ (y >> 1) ^ ((y & 1) ? 0x9908b0dfUL : 0);
    }
}
void _start(void){
    seed(7);
    twist4();
    for (int i = 0; i < 4; i++) { putx(mt[i]); puts_(i==3?"\n":" "); }
    sys_exit(0);
}
