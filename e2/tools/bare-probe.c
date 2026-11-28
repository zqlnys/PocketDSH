typedef unsigned long u64;
typedef long i64;
static long sys_write(long fd, const void *buf, long n) {
    register long x8 __asm__("x8") = 64;
    register long x0 __asm__("x0") = fd;
    register const void *x1 __asm__("x1") = buf;
    register long x2 __asm__("x2") = n;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return x0;
}
static void sys_exit(long c) { register long x8 __asm__("x8") = 93; register long x0 __asm__("x0") = c;
    __asm__ volatile("svc 0" :: "r"(x0), "r"(x8) : "memory"); for(;;){} }
static long slen(const char *s){long n=0;while(s[n])n++;return n;}
static void puts_(const char *s){sys_write(1,s,slen(s));}
static void putn(long v){char b[24];int i=24;if(!v){puts_("0");return;}int neg=v<0;unsigned long u=neg?(unsigned long)-v:(unsigned long)v;
    while(u){b[--i]='0'+(u%10);u/=10;} if(neg)b[--i]='-'; sys_write(1,b+i,24-i);}
static void putx(unsigned long v){char b[18];b[0]='0';b[1]='x';int i=18;
    for(int k=0;k<16;k++){int d=(v>>(4*(15-k)))&0xF;b[2+k]=d<10?'0'+d:'a'+d-10;} sys_write(1,b,18);(void)i;}

/* The layout from Include/datetime.h: PyObject_HEAD (16) + Py_hash_t hashcode (8) + char hastzinfo (1)
   + unsigned char data[10]. */
typedef struct { u64 ob_refcnt, ob_type; i64 hashcode; char hastzinfo; unsigned char data[10]; } DT;

__attribute__((noinline)) static void set_date_fields(DT *self, int y, int m, int d) {
    self->hashcode = -1;
    self->data[0] = (unsigned char)((y & 0xff00) >> 8);
    self->data[1] = (unsigned char)(y & 0x00ff);
    self->data[2] = (unsigned char)m;
    self->data[3] = (unsigned char)d;
}

static DT obj;

void _start(void) {
    obj.hastzinfo = 0;
    set_date_fields(&obj, 2021, 7, 15);
    obj.data[4] = 11; obj.data[5] = 22; obj.data[6] = 33;
    puts_("year="); putn((obj.data[0] << 8) | obj.data[1]);
    puts_(" month="); putn(obj.data[2]);
    puts_(" day="); putn(obj.data[3]);
    puts_(" hour="); putn(obj.data[4]);
    puts_("\n");
    sys_exit(0);
}
