/*
 * Copyright (C)2015-2019 Haxe Foundation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */
#include <hl.h>
#include <hlmodule.h>
#include "hlsystem.h"

#ifdef HL_LINUX
#include <semaphore.h>
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#if defined(HL_MAC)
#include <sys/stat.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <execinfo.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#endif

#ifdef HL_LINUX
#include <errno.h>
#endif

#if defined(__GLIBC__)
#if __GLIBC_PREREQ(2, 30)
// tgkill is present
#else
// int tgkill(pid_t tgid, pid_t tid, int sig)
#define tgkill(tgid, tid, sig) syscall(SYS_tgkill, tgid, tid, sig)
#endif
#endif

#define MAX_STACK_SIZE (8 << 20)
#define MAX_STACK_COUNT 2048

HL_API double hl_sys_time( void );
HL_API void hl_setup_profiler( void *, void * );
int hl_module_capture_stack_range( void *stack_top, void **stack_ptr, void **out, int size );
uchar *hl_module_resolve_symbol_full( void *addr, uchar *out, int *outSize, int **r_debug_addr );

typedef struct _thread_handle thread_handle;
typedef struct _profile_data profile_data;

struct _thread_handle {
	int tid;
#	ifdef HL_WIN
	HANDLE h;
#	endif
	hl_thread_info *inf;
	char name[128];
	thread_handle *next;
};

struct _profile_data {
	int currentPos;
	int dataSize;
	unsigned char *data;
	profile_data *next;
};

typedef struct {
	profile_data *r;
	int pos;
} profile_reader;

static struct {
	int sample_count;               // sampling rate of the active session; 0 while idle
	volatile int profiling_pause;
	volatile bool setup_pause;      // the pause installed by hl_profile_setup(-1) (not started with --profile)
	volatile bool stopLoop;
	volatile bool waitLoop;
	volatile bool loop_running;     // the sampling thread has started and not yet finished
	volatile int busy;              // serialises start/stop: sessions never overlap
	thread_handle *handles;
	thread_handle *olds;
	void **tmpMemory;
	void *stackOut[MAX_STACK_COUNT];
	profile_data *record;
	profile_data *first_record;
#	if defined(HL_LINUX) || defined(HL_MAC)
	struct sigaction old_action;
	bool sig_installed;
#	endif
} data = {0};

#if defined(_MSC_VER)
#	define PROF_TRY_LOCK()	(InterlockedCompareExchange((volatile LONG*)&data.busy,1,0) == 0)
#	define PROF_UNLOCK()	InterlockedExchange((volatile LONG*)&data.busy,0)
#	define PROF_BARRIER()	MemoryBarrier()
#else
#	define PROF_TRY_LOCK()	__sync_bool_compare_and_swap(&data.busy,0,1)
#	define PROF_UNLOCK()	__sync_lock_release(&data.busy)
#	define PROF_BARRIER()	__sync_synchronize()
#endif

static void prof_sleep_ms( int ms ) {
#	ifdef HL_WIN
	Sleep(ms);
#	else
	usleep(ms * 1000);
#	endif
}

#ifdef HL_LINUX
static struct
{
	sem_t msg2;
	sem_t msg3;
	sem_t msg4;
	ucontext_t context;
} shared_context;

static void sigprof_handler(int sig, siginfo_t *info, void *ucontext)
{
	ucontext_t *ctx = ucontext;
	int saved_errno = errno;
	shared_context.context = *ctx;
	sem_post(&shared_context.msg2);
	// other signals may interrupt the wait: the sampler is still going to release us
	while( sem_wait(&shared_context.msg3) != 0 && errno == EINTR ) {}
	sem_post(&shared_context.msg4);
	errno = saved_errno;
}
#elif defined(HL_MAC)
static struct
{
	dispatch_semaphore_t msg2;
	dispatch_semaphore_t  msg3;
	dispatch_semaphore_t  msg4;
	ucontext_t context;
} shared_context;

static void sigprof_handler(int sig, siginfo_t *info, void *ucontext)
{
	ucontext_t *ctx = ucontext;
	shared_context.context = *ctx;
	dispatch_semaphore_signal(shared_context.msg2);
	dispatch_semaphore_wait(shared_context.msg3, DISPATCH_TIME_FOREVER);
	dispatch_semaphore_signal(shared_context.msg4);
}
#endif

static void *get_thread_stackptr( thread_handle *t, void **eip ) {
#ifdef HL_WIN_DESKTOP
	CONTEXT c;
	c.ContextFlags = CONTEXT_CONTROL;
	if( !GetThreadContext(t->h,&c) ) return NULL;
#	ifdef HL_64
	*eip = (void*)c.Rip;
	return (void*)c.Rsp;
#	else
	*eip = (void*)c.Eip;
	return (void*)c.Esp;
#	endif
#elif defined(HL_LINUX) && (defined(__x86_64__) || defined(__i386__))
#	ifdef HL_64
	*eip = (void*)shared_context.context.uc_mcontext.gregs[REG_RIP];
	return (void*)shared_context.context.uc_mcontext.gregs[REG_RSP];
#	else
	*eip = (void*)shared_context.context.uc_mcontext.gregs[REG_EIP];
	return (void*)shared_context.context.uc_mcontext.gregs[REG_ESP];
#	endif
#elif defined(HL_LINUX) && defined(__aarch64__)
	// Linux/Android ARM64: uc_mcontext has direct regs[] / sp / pc fields.
	*eip = (void*)shared_context.context.uc_mcontext.pc;
	return (void*)shared_context.context.uc_mcontext.sp;
#elif defined(HL_MAC) && defined(__x86_64__)
	struct __darwin_mcontext64 *mcontext = shared_context.context.uc_mcontext;
	if (mcontext != NULL) {
		*eip = (void*)mcontext->__ss.__rip;
		return (void*)mcontext->__ss.__rsp;
	}
	return NULL;
#else
	return NULL;
#endif
}

static void thread_data_init( thread_handle *t ) {
#ifdef HL_WIN
	t->h = OpenThread(THREAD_ALL_ACCESS,FALSE, t->tid);
#endif
}

static void thread_data_free( thread_handle *t ) {
#ifdef HL_WIN
	CloseHandle(t->h);
#endif
}

static bool pause_thread( thread_handle *t, bool b ) {
#ifdef HL_WIN
	if( b )
		return (int)SuspendThread(t->h) >= 0;
	else {
		ResumeThread(t->h);
		return true;
	}
#elif defined(HL_LINUX)
	if( b ) {
		// a thread that vanished (ESRCH) will never answer: do not wait for it
		if( tgkill(getpid(), t->tid, SIGPROF) != 0 ) return false;
		while( sem_wait(&shared_context.msg2) != 0 ) if( errno != EINTR ) return false;
		return true;
	} else {
		sem_post(&shared_context.msg3);
		while( sem_wait(&shared_context.msg4) != 0 ) if( errno != EINTR ) return false;
		return true;
	}
#elif defined(HL_MAC)
	if( b ) {
		pthread_kill( t->inf->pthread_id, SIGPROF);
		return dispatch_semaphore_wait(shared_context.msg2, DISPATCH_TIME_FOREVER) == 0;
	} else {
		dispatch_semaphore_signal(shared_context.msg3);
		return dispatch_semaphore_wait(shared_context.msg4, DISPATCH_TIME_FOREVER) == 0;
	}
	return false;
#else
	return false;
#endif
}

static void record_data( void *ptr, int size ) {
	profile_data *r = data.record;
	if( !r || r->currentPos + size > r->dataSize ) {
		r = malloc(sizeof(profile_data));
		if( !r ) return;
		r->currentPos = 0;
		r->dataSize = 1 << 20;
		r->data = malloc(r->dataSize);
		r->next = NULL;
		if( !r->data ) {
			free(r);
			return;
		}
		if( data.record )
			data.record->next = r;
		else
			data.first_record = r;
		data.record = r;
		fflush(stdout);
	}
	memcpy(r->data + r->currentPos, ptr, size);
	r->currentPos += size;
}

static void read_thread_data( thread_handle *t ) {
	if( !pause_thread(t,true) )
		return;
	void *eip;
	void *stack = get_thread_stackptr(t,&eip);
	if( !stack ) {
		pause_thread(t,false);
		return;
	}

#if defined(HL_LINUX) || defined(HL_MAC)
	// the stack pointer must lie inside the thread's registered stack: never read memory we can't vouch for
	if( (char*)stack >= (char*)t->inf->stack_top || (char*)t->inf->stack_top - (char*)stack > MAX_STACK_SIZE ) {
		pause_thread(t,false);
		return;
	}
	int count = hl_module_capture_stack_range(t->inf->stack_top, stack, data.stackOut, MAX_STACK_COUNT);
	pause_thread(t, false);
#else
	int size = (int)((unsigned char*)t->inf->stack_top - (unsigned char*)stack);
	if( size <= 0 ) {
		// the stack pointer is not below the registered stack top (e.g. a mis-registered thread): nothing to vouch for
		pause_thread(t,false);
		return;
	}
	if( size > MAX_STACK_SIZE-32 ) size = MAX_STACK_SIZE-32;
#if defined(HL_WIN_DESKTOP) && defined(HL_VCC)
	// it seems we rarely can't make a first read on the thread stack, let's ignore errors and wait.
	__try {
#endif
		memcpy(data.tmpMemory + 2,stack,size);
#if defined(HL_WIN_DESKTOP) && defined(HL_VCC)
	} __except(EXCEPTION_EXECUTE_HANDLER) {
	}
#endif
	pause_thread(t, false);
	data.tmpMemory[0] = eip;
	data.tmpMemory[1] = stack;
	size += sizeof(void*) * 2;

	int count = hl_module_capture_stack_range((char*)data.tmpMemory+size, (void**)data.tmpMemory, data.stackOut, MAX_STACK_COUNT);
#endif
	int eventId = count | 0x80000000;
	double time = hl_sys_time();
	hl_threads_info *gc = hl_gc_threads_info();
	if( gc->stopping_world ) eventId |= 0x40000000;
	record_data(&time,sizeof(double));
	record_data(&t->tid,sizeof(int));
	record_data(&eventId,sizeof(int));
	record_data(data.stackOut,sizeof(void*)*count);
	if( *t->inf->thread_name && !*t->name )
		memcpy(t->name, t->inf->thread_name, sizeof(t->name));
}

static void hl_profile_loop( void *_ ) {
	double wait_time = 1. / data.sample_count;
	double next = hl_sys_time();
	hl_threads_info *threads = hl_gc_threads_info();
	data.tmpMemory = malloc(MAX_STACK_SIZE);
	while( !data.stopLoop ) {
		double t = hl_sys_time();
		if( t < next || data.profiling_pause ) {
			if( !(t < next) ) next = t;
			data.waitLoop = false;
			if( data.profiling_pause ) prof_sleep_ms(1);
			continue;
		}
		int i;
		thread_handle *prev = NULL;
		thread_handle *cur = data.handles;
		// Threads register and unregister (and are freed) under the GC lock: sample under it too, or a
		// thread exiting mid-sample leaves us reading freed memory.
		hl_mutex_acquire(threads->global_lock);
		for(i=0;i<threads->count;i++) {
			hl_thread_info *t = threads->threads[i];
			if( t->flags & HL_THREAD_INVISIBLE ) continue;

			if( !cur || cur->tid != t->thread_id ) {
				// have we lost a thread ?
				thread_handle *h = cur;
				thread_handle *hprev = prev;
				while( h ) {
					if( h->tid == t->thread_id ) {
						// remove from previous queue
						if( hprev ) {
							hprev->next = h->next;
						} else {
							data.handles = h->next;
						}
						// insert at current position
						if( prev ) {
							h->next = prev->next;
							prev->next = h;
						} else {
							h->next = data.handles;
							data.handles = h;
						}
						break;
					}
					hprev = h;
					h = h->next;
				}
				if( !h ) {
					h = malloc(sizeof(thread_handle));
					memset(h,0,sizeof(thread_handle));
					h->tid = t->thread_id;
					thread_data_init(h);
					h->next = cur;
					cur = h;
					if( prev == NULL ) data.handles = h; else prev->next = h;
				}
			}
			cur->inf = t;
			if( (t->flags & HL_THREAD_PROFILER_PAUSED) == 0 )
				read_thread_data(cur);
			prev = cur;
			cur = cur->next;
		}
		hl_mutex_release(threads->global_lock);
		if( prev ) prev->next = NULL; else data.handles = NULL;
		while( cur != NULL ) {
			thread_handle *n;
			thread_data_free(cur);
			n = cur->next;
			if( *cur->name ) {
				cur->next = data.olds;
				data.olds = cur;
			} else
				free(cur);
			cur = n;
		}
		next += wait_time;
	}
	free(data.tmpMemory);
	data.tmpMemory = NULL;
	PROF_BARRIER(); // publish every record the loop wrote before the session owner (which reads them) sees the flag drop
	data.loop_running = false; // last: the session owner frees everything else once it sees this
}

static void profile_event( int code, vbyte *data, int dataLen );

static void profile_free_records( void ) {
	profile_data *d = data.first_record;
	while( d ) {
		profile_data *n = d->next;
		free(d->data);
		free(d);
		d = n;
	}
	data.first_record = NULL;
	data.record = NULL;
}

static void profile_reset( void ) {
	profile_free_records();
	while( data.handles ) {
		thread_handle *n = data.handles->next;
		thread_data_free(data.handles);
		free(data.handles);
		data.handles = n;
	}
	while( data.olds ) {
		thread_handle *n = data.olds->next;
		free(data.olds);
		data.olds = n;
	}
}

#if defined(HL_THREADS) && (defined(HL_WIN_DESKTOP) || defined(HL_LINUX) || defined (HL_MAC))
#	define PROFILER_SUPPORTED
#endif

#ifdef PROFILER_SUPPORTED

static void profile_platform_end( void );

static bool profile_platform_begin( void ) {
#	ifdef HL_LINUX
	sem_init(&shared_context.msg2, 0, 0);
	sem_init(&shared_context.msg3, 0, 0);
	sem_init(&shared_context.msg4, 0, 0);
#	elif defined(HL_MAC)
	shared_context.context.uc_mcontext = NULL;
	shared_context.msg2 = dispatch_semaphore_create(0);
	shared_context.msg3 = dispatch_semaphore_create(0);
	shared_context.msg4 = dispatch_semaphore_create(0);
#	endif
#	if defined(HL_LINUX) || defined(HL_MAC)
	struct sigaction action = {0};
	action.sa_sigaction = sigprof_handler;
	action.sa_flags = SA_SIGINFO | SA_RESTART;
	sigemptyset(&action.sa_mask);
	if( sigaction(SIGPROF, &action, &data.old_action) != 0 ) {
		profile_platform_end();
		return false;
	}
	data.sig_installed = true;
#	endif
	return true;
}

static void profile_platform_end( void ) {
#	if defined(HL_LINUX) || defined(HL_MAC)
	// the sampling thread is gone and every signal it sent was answered: nothing is in flight
	if( data.sig_installed ) {
		sigaction(SIGPROF, &data.old_action, NULL);
		data.sig_installed = false;
	}
#	endif
#	ifdef HL_LINUX
	sem_destroy(&shared_context.msg2);
	sem_destroy(&shared_context.msg3);
	sem_destroy(&shared_context.msg4);
#	elif defined(HL_MAC)
	dispatch_release(shared_context.msg2);
	dispatch_release(shared_context.msg3);
	dispatch_release(shared_context.msg4);
#	endif
}

#endif

static int profile_session_start( int sample_count, bool reset_pause ) {
#	ifndef PROFILER_SUPPORTED
	return HL_PROFILE_UNSUPPORTED;
#	else
	hl_setup_profiler(profile_event,hl_profile_end);
	if( !PROF_TRY_LOCK() ) return HL_PROFILE_BUSY;
	if( data.sample_count ) {
		PROF_UNLOCK();
		return HL_PROFILE_ACTIVE;
	}
	profile_reset();
	if( reset_pause ) {
		data.profiling_pause = 0;
		data.setup_pause = false;
	}
	data.stopLoop = false;
	data.waitLoop = false;
	data.sample_count = sample_count;
	if( !profile_platform_begin() ) {
		data.sample_count = 0;
		PROF_UNLOCK();
		return HL_PROFILE_FAILED;
	}
	data.loop_running = true;
	if( hl_thread_start(hl_profile_loop,NULL,false) == NULL ) {
		data.loop_running = false;
		profile_platform_end();
		data.sample_count = 0;
		PROF_UNLOCK();
		return HL_PROFILE_FAILED;
	}
	PROF_UNLOCK();
	return HL_PROFILE_OK;
#	endif
}

int hl_profile_start( int sample_count ) {
	return profile_session_start(sample_count,true);
}

void hl_profile_setup( int sample_count ) {
#	ifdef PROFILER_SUPPORTED
	hl_setup_profiler(profile_event,hl_profile_end);
	if( sample_count < 0 ) {
		// was not started with --profile : pause until we get start event
		if( !data.sample_count && !data.setup_pause ) {
			data.setup_pause = true;
			data.profiling_pause++;
		}
		return;
	}
	profile_session_start(sample_count,false);
#	endif
}

static bool read_profile_data( profile_reader *r, void *ptr, int size ) {
	while( size ) {
		if( r->r == NULL ) return false;
		int bytes = r->r->currentPos - r->pos;
		if( bytes > size ) bytes = size;
		if( ptr ) memcpy(ptr, r->r->data + r->pos, bytes);
		size -= bytes;
		r->pos += bytes;
		if( r->pos == r->r->currentPos ) {
			r->r = r->r->next;
			r->pos = 0;
		}
	}
	return true;
}

static int write_names( thread_handle *h, FILE *f ) {
	int count = 0;
	while( h ) {
		if( *h->name ) {
			if( f ) {
				int len = (int)strlen(h->name);
				fwrite(&h->tid,1,4,f);
				fwrite(&len,1,4,f);
				fwrite(h->name,1,len,f);
			} else
				count++;
		}
		h = h->next;
	}
	return count;
}

/* `filename` is UTF-8 (it comes from Python): the ANSI fopen() cannot open a non-ASCII path on Windows. */
static FILE *profile_fopen( const char *filename ) {
#	ifdef HL_WIN
	wchar_t wide[1024];
	if( MultiByteToWideChar(CP_UTF8,0,filename,-1,wide,(int)(sizeof(wide)/sizeof(wide[0]))) == 0 ) return NULL;
	return _wfopen(wide,L"wb");
#	else
	return fopen(filename,"wb");
#	endif
}

/* Writes the recorded data to `filename`. Returns the number of samples, or -1 if the file could not be written.
   The sampling thread must not be recording meanwhile (stopped, or paused with its acknowledgement). */
static int profile_write( const char *filename ) {
	int bufSize = 1 << 16;
	char *buf = malloc(bufSize);
	void **stackOut = malloc(sizeof(void*) * MAX_STACK_COUNT);
	FILE *f = buf && stackOut ? profile_fopen(filename) : NULL;
	if( !f ) {
		free(buf);
		free(stackOut);
		return -1;
	}
	printf("Writing profiling data...\n");
	fflush(stdout);

	int version = HL_VERSION;
	fwrite("PROF",1,4,f);
	fwrite(&version,1,4,f);
	fwrite(&data.sample_count,1,4,f);
	profile_reader r;
	r.r = data.first_record;
	r.pos = 0;
	int samples = 0;
	while( true ) {
		double time;
		int i, tid, eventId;
		if( !read_profile_data(&r,&time, sizeof(double)) ) break;
		read_profile_data(&r,&tid,sizeof(int));
		read_profile_data(&r,&eventId,sizeof(int));
		fwrite(&time,1,8,f);
		fwrite(&tid,1,4,f);
		fwrite(&eventId,1,4,f);
		if( eventId < 0 ) {
			int count = eventId & 0x3FFFFFFF;
			if( count > MAX_STACK_COUNT ) break; // corrupt record: stop rather than overrun
			read_profile_data(&r,stackOut,sizeof(void*)*count);
			for(i=0;i<count;i++) {
				uchar outStr[256];
				int outSize = 256;
				int *debug_addr = NULL;
				hl_module_resolve_symbol_full(stackOut[i],outStr,&outSize,&debug_addr);
				if( debug_addr == NULL ) {
					int bad = -1;
					fwrite(&bad,1,4,f);
				} else {
					fwrite(debug_addr,1,8,f);
					if( (debug_addr[0] & 0x80000000) == 0 ) {
						debug_addr[0] |= 0x80000000;
						fwrite(&outSize,1,4,f);
						fwrite(outStr,1,outSize*sizeof(uchar),f);
					}
				}
			}
			samples++;
		} else {
			int size;
			read_profile_data(&r,&size, sizeof(int));
			fwrite(&size,1,4,f);
			while( size > 0 ) {
				int k = size > bufSize ? bufSize : size;
				read_profile_data(&r,buf,k);
				fwrite(buf,1,k,f);
				size -= k;
			}
		}
	}
	double tend = -1;
	fwrite(&tend,1,8,f);

	// reset debug_addr flags (allow further dumps)
	r.r = data.first_record;
	r.pos = 0;
	while( true ) {
		int i, eventId;
		if( !read_profile_data(&r,NULL, sizeof(double) + sizeof(int)) ) break;
		read_profile_data(&r,&eventId,sizeof(int));
		if( eventId < 0 ) {
			int count = eventId & 0x3FFFFFFF;
			if( count > MAX_STACK_COUNT ) break;
			read_profile_data(&r,stackOut,sizeof(void*)*count);
			for(i=0;i<count;i++) {
				int *debug_addr = NULL;
				hl_module_resolve_symbol_full(stackOut[i],NULL,NULL,&debug_addr);
				if( debug_addr )
					debug_addr[0] &= 0x7FFFFFFF;
			}
		} else {
			int size;
			read_profile_data(&r,&size,sizeof(int));
			read_profile_data(&r,NULL,size);
		}
	}
	// dump threads names
	int names_count = write_names(data.handles,NULL) + write_names(data.olds,NULL);
	fwrite(&names_count,1,4,f);
	write_names(data.handles,f);
	write_names(data.olds,f);
	// done
	bool failed = ferror(f) != 0;
	if( fclose(f) != 0 ) failed = true;
	free(buf);
	free(stackOut);
	if( failed ) return -1;
	printf("%d profile samples saved\n", samples);
	return samples;
}

/* Waits until the sampling thread is between two samples and keeps it there (undone by profiling_pause--). */
static void pause_loop( void ) {
	data.profiling_pause++;
	if( !data.loop_running ) return;
	// the sampling thread takes the GC lock: a collection waiting for us must not wait on a thread spinning here
	bool blocking = hl_get_thread() != NULL;
	if( blocking ) hl_blocking(true);
	data.waitLoop = true;
	while( data.waitLoop && data.loop_running ) {}
	if( blocking ) hl_blocking(false);
}

static int profile_session_stop( const char *file, int *samples ) {
	if( !PROF_TRY_LOCK() ) return HL_PROFILE_BUSY;
	if( !data.sample_count ) {
		PROF_UNLOCK();
		return HL_PROFILE_IDLE;
	}
	// Stop sampling FIRST and wait until the sampling thread has really exited: dumping while it records
	// shares the record list and its buffers with a thread that keeps appending to them.
	bool blocking = hl_get_thread() != NULL;
	if( blocking ) hl_blocking(true);
	data.stopLoop = true;
	while( data.loop_running ) prof_sleep_ms(1);
	PROF_BARRIER(); // pairs with the barrier before loop_running = false: the records below are now ours
	data.stopLoop = false;
#	ifdef PROFILER_SUPPORTED
	profile_platform_end();
#	endif
	int n = profile_write(file ? file : "hlprofile.dump");
	profile_reset();
	data.sample_count = 0;
	data.profiling_pause = 0;
	data.setup_pause = false;
	if( blocking ) hl_blocking(false);
	PROF_UNLOCK();
	if( n < 0 ) return HL_PROFILE_WRITE_FAILED;
	if( samples ) *samples = n;
	return HL_PROFILE_OK;
}

int hl_profile_stop( const char *file, int *samples ) {
	return profile_session_stop(file,samples);
}

void hl_profile_end() {
	// at exit (and from the profiler's exit hook): write whatever an active session recorded
	profile_session_stop(NULL,NULL);
}

static void profile_event( int code, vbyte *ptr, int dataLen ) {
	switch( code ) {
	case -1:
		hl_get_thread()->flags |= HL_THREAD_PROFILER_PAUSED;
		break;
	case -2:
		hl_get_thread()->flags &= ~HL_THREAD_PROFILER_PAUSED;
		break;
	case -3:
		pause_loop();
		profile_free_records();
		data.profiling_pause--;
		break;
	case -4:
		data.profiling_pause++;
		break;
	case -5:
		if( data.profiling_pause > 0 ) data.profiling_pause--;
		break;
	case -6:
		if( data.first_record ) {
			pause_loop();
			profile_write(ptr == NULL ? "hlprofile.dump" : hl_to_utf8((uchar*)ptr));
			data.profiling_pause--;
		}
		break;
	case -7:
		{
			uchar *end = NULL;
			hl_profile_setup( ptr ? utoi((uchar*)ptr,&end) : 1000);
		}
		break;
	case -8:
		hl_get_thread()->flags |= HL_THREAD_INVISIBLE;
		break;
	default:
		if( code < 0 ) return;
		if( !data.sample_count || data.profiling_pause || (code != 0 && (hl_get_thread()->flags & HL_THREAD_PROFILER_PAUSED)) ) return;
		pause_loop();
		double time = hl_sys_time();
		record_data(&time,sizeof(double));
		record_data(&hl_get_thread()->thread_id,sizeof(int));
		record_data(&code,sizeof(int));
		record_data(&dataLen,sizeof(int));
		record_data(ptr,dataLen);
		data.profiling_pause--;
		break;
	}
}
