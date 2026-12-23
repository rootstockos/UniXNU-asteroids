#include <stdint.h>
int asteroids_safe_read32(const volatile uint32_t *at, uint32_t *value);
static void s(const char *p){while(*p)*(volatile uint32_t*)0x09000000=*p++;}
static void h(uint64_t v){for(int i=60;i>=0;i-=4)*(volatile uint32_t*)0x09000000="0123456789abcdef"[(v>>i)&15];}
static __attribute__((noreturn)) void end(int code){register uint64_t x0 __asm__("x0")=0x18;(void)code;__asm__ volatile("mov x0,%0\n hvc #0"::"r"(0x84000008ull));(void)x0;for(;;);}
void bad(uint64_t esr,uint64_t elr){s("UNEXPECTED EXCEPTION esr ");h(esr);s(" elr ");h(elr);s("\n");end(1);}
static uint64_t vbar(void){uint64_t v;__asm__("mrs %0,vbar_el1":"=r"(v));return v;}
static uint64_t daif(void){uint64_t v;__asm__("mrs %0,daif":"=r"(v));return v;}
static int fails;
#define CHECK(x) do{if(!(x)){++fails;s("FAILED " #x "\n");}}while(0)
int main(void){
	static volatile uint32_t word=0x12345678;uint32_t v;const uint64_t b=vbar();
	for(int sp=0;sp<2;++sp)for(int masked=0;masked<2;++masked){
		if(sp)__asm__ volatile("mov x1,sp\n msr spsel,#1\n mov sp,x1":::"x1");
		else __asm__ volatile("mov x1,sp\n msr spsel,#0\n mov sp,x1":::"x1");
		if(masked)__asm__ volatile("msr daifset,#0xf");else __asm__ volatile("msr daifclr,#0x4");
		const uint64_t d=daif();
		for(int i=0;i<100;++i){
			v=0;CHECK(asteroids_safe_read32(&word,&v)==0&&v==0x12345678);
			v=0;CHECK(asteroids_safe_read32((void*)0x09000fe0,&v)==0&&v==0x11);     // the UART's id register: a device that answers
			v=5;CHECK(asteroids_safe_read32((void*)0x0b000000,&v)==1&&v==0);        // nothing answers here: an external abort
			CHECK(vbar()==b&&daif()==d);
		}
	}
	s(fails?"safe read: FAILED\n":"safe read: ok\n");
	s("control, a plain load: ");(void)*(volatile uint32_t*)0x0b000000;s("NO EXCEPTION\n");end(0);
}
