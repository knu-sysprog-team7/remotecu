#include <stdlib.h>
#include <stdint.h>
#include <time.h>
#include "pthread.h"
#define WIN __declspec(dllimport)
WIN void AcquireSRWLockExclusive(void *);
WIN void ReleaseSRWLockExclusive(void *);
WIN int SleepConditionVariableSRW(void *, void *, unsigned long, unsigned long);
WIN void WakeAllConditionVariable(void *);
WIN void *CreateThread(void *, size_t, unsigned long (*)(void *), void *, unsigned long, unsigned long *);
WIN unsigned long WaitForSingleObject(void *, unsigned long);
WIN int CloseHandle(void *);
WIN unsigned long TlsAlloc(void);
WIN void *TlsGetValue(unsigned long);
WIN int TlsSetValue(unsigned long, void *);
WIN int QueryPerformanceCounter(int64_t *);
WIN int QueryPerformanceFrequency(int64_t *);
WIN void Sleep(unsigned long);

void __main(void) {}
int pthread_mutex_init(pthread_mutex_t *p, const void *a) { (void)a; p->value=0; return 0; }
int pthread_mutex_destroy(pthread_mutex_t *p) { (void)p; return 0; }
int pthread_mutex_lock(pthread_mutex_t *p) { AcquireSRWLockExclusive(p); return 0; }
int pthread_mutex_unlock(pthread_mutex_t *p) { ReleaseSRWLockExclusive(p); return 0; }
int pthread_cond_init(pthread_cond_t *p, const void *a) { (void)a; p->value=0; return 0; }
int pthread_cond_destroy(pthread_cond_t *p) { (void)p; return 0; }
int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m)
{ return SleepConditionVariableSRW(c, m, 0xffffffffUL, 0) ? 0 : 1; }
int pthread_cond_broadcast(pthread_cond_t *p) { WakeAllConditionVariable(p); return 0; }
struct start { void *(*function)(void *); void *arg; };
static unsigned long start_thread(void *p)
{
    struct start value=*(struct start *)p; free(p); value.function(value.arg); return 0;
}
int pthread_create(pthread_t *t, const void *attrs, void *(*fn)(void *), void *arg)
{
    (void)attrs;
    struct start *p=malloc(sizeof *p); if (!p) return 1;
    p->function=fn; p->arg=arg;
    *t=CreateThread(NULL,0,start_thread,p,0,NULL);
    if (!*t) {free(p); return 1;} return 0;
}
int pthread_join(pthread_t t, void **result)
{ if(result) *result=NULL; int error=WaitForSingleObject(t,0xffffffffUL)!=0; CloseHandle(t); return error; }
int pthread_key_create(pthread_key_t *key, void (*dtor)(void *))
{ (void)dtor; *key=TlsAlloc(); return *key==0xffffffffUL; }
void *pthread_getspecific(pthread_key_t key) { return TlsGetValue(key); }
int pthread_setspecific(pthread_key_t key, const void *value) { return TlsSetValue(key,(void *)value) ? 0:1; }
int pthread_once(pthread_once_t *once, void (*fn)(void))
{
    static pthread_mutex_t mutex=PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mutex); if (!*once) {fn(); *once=1;} pthread_mutex_unlock(&mutex); return 0;
}
int clock_gettime(int clock, struct timespec *ts)
{
    (void)clock; int64_t count,frequency;
    if(!QueryPerformanceCounter(&count) || !QueryPerformanceFrequency(&frequency)) return -1;
    ts->tv_sec=(time_t)(count/frequency);
    ts->tv_nsec=(long)((count%frequency)*1000000000LL/frequency); return 0;
}
int nanosleep(const struct timespec *t, struct timespec *remaining)
{ (void)remaining; Sleep((unsigned long)(t->tv_sec*1000+(t->tv_nsec+999999)/1000000)); return 0; }
