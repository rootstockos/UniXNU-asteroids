/* arm64test: a plain arm64 program, as third-party apps are, to count how often one starts (lab images).
 *
 *   n=0; bad=0; while [ $n -lt 200 ]; do arm64test >/dev/null || { bad=$((bad+1)); last=$?; }; n=$((n+1)); done; echo "$bad of $n failed, last status $last"
 *
 * Status 0: started, and every step below worked. 139: killed by SIGSEGV, which is what a signed pointer in the shared cache does before main.
 * 11 to 17: the step that gave a wrong result. The steps are the places where arm64 code and the arm64e system libraries hand each other code
 * pointers and return addresses. */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if __has_feature(ptrauth_calls) || !defined(__arm64__)
#error "build this one for arm64, not arm64e"
#endif

static int compare(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }
static void *thread(void *value) { return (char *)value + 1; }
static volatile sig_atomic_t caught;
static void on_signal(int number) { caught = number; }

int main(void)
{
	@autoreleasepool {
		/* libc calls back into this program */
		int numbers[] = {5, 3, 9, 1};
		qsort(numbers, 4, sizeof(numbers[0]), compare);
		if (numbers[0] != 1 || numbers[3] != 9) return 11;

		void *result = NULL;
		pthread_t worker;
		if (pthread_create(&worker, NULL, thread, (void *)41) || pthread_join(worker, &result) || result != (void *)42) return 12;

		/* the kernel's signal frame and the way back */
		signal(SIGUSR1, on_signal);
		raise(SIGUSR1);
		if (caught != SIGUSR1) return 13;

		jmp_buf state;
		volatile int jumps = 0;
		if (setjmp(state) == 0) { jumps++; longjmp(state, 1); }
		if (jumps != 1) return 14;

		/* the unwinder walks frames of both kinds */
		BOOL thrown = NO;
		@try { (void)[@[] objectAtIndex:3]; } @catch (NSException *exception) { thrown = [exception.name isEqualToString:NSRangeException]; }
		if (!thrown) return 15;

		__block int blocks = 0;
		dispatch_sync(dispatch_queue_create("arm64test", NULL), ^{ blocks++; });
		[@[@1, @2] enumerateObjectsUsingBlock:^(id object, NSUInteger index, BOOL *stop) { (void)object; (void)index; (void)stop; blocks++; }];
		if (blocks != 3) return 16;

		/* a function pointer of the shared cache: no bits above the address in an arm64 process */
		void *function = dlsym(RTLD_DEFAULT, "CFRetain");
		if (function == NULL || (uintptr_t)function >> 47) return 17;
		puts("arm64: started, all steps ok");
	}
	return 0;
}
