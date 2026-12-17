"""Feed work across the real pool completion and preclaim boundary."""
import tempfile
import subprocess
from pathlib import Path
src=Path(__file__).resolve().parents[2]/'engine/libs/spurs'
source=(src/'wws_runner.c').read_text()
def body(start,end):
    return source[source.index(start):source.index(end,source.index(start))]
unit=r"""
#include <stdint.h>
#include <stdio.h>
#include <assert.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "wws_sync.h"
#include "wws_collision.h"
#define LD(x) __atomic_load_n(&(x),__ATOMIC_RELAXED)
static int s_collision_assist=1,s_threads=3,s_fast=1,s_sticky=1,s_sweep_ms=0;
static uint64_t s_wake_sent,s_wake_skipped;
#define hz_occl_thread_may_build() ((void)0)
"""
unit+=body('#define MAX_MGRS','static mgr_state* s_mgr[')
unit+=body('static void collision_refresh_locked(', '/* the SPU numbers')
unit+=r"""
static mgr_state edge,collision;
static void advance_locked(mgr_state *m,uint32_t slot){
    slot_state *ss=m->s+slot;
    while(ss->k<ss->claimed && ss->done[ss->k])++ss->k;
}
/* These queues already contain claimed jobs. There are no additional
 * producer descriptors or sleeping consumers in the fixture. */
static void claim_locked(mgr_state *m){}
static int want_met_locked(mgr_state *m){return 0;}
"""
unit+=body('static __thread int t_pop_next;', '/* the claim after a job')
unit+=body('static __attribute__((noinline)) int sticky_pop(', '/* ---- running a job')
unit+=body('#define POOL_MAX', 'static void run_one(')
unit+=body('static __attribute__((noinline)) uint64_t pool_since_after_job(', 'static void* pool_main(')
unit+=r"""
static int late;
/* E = ordinary origin, C = redirected collision, P = pool collision. */
static unsigned served[2], n;
static char stream[128];
typedef int wws_worker;
#define PS3_PLACE_SPU 0
#define ps3_host_place_self(x) ((void)0)
static int dummy;
#define wws_worker_create(x) (&dummy)
#define worker_for(t,w,m,id) (w)
static void sweep_owned(void){ abort(); }
static mgr_state *ready_pop(int sweeper) {
    if (edge.qh!=edge.qt) return &edge;
    if (collision.qh!=collision.qt) return &collision;
    pthread_exit(NULL);
}
static void fill(mgr_state *m,int mod,unsigned count){
    wws_mutex_lock(&m->lock);
    for(unsigned i=0;i<count;i++){
        unsigned index=m->s[1].claimed++;
        qjob q={.slot=1,.index=index,.module=mod,.t_push=index+1};
        ++m->running;
        mq_push_locked(m,&q);
    }
    wws_mutex_unlock(&m->lock);
}

static void *producer(void *arg) {
    fill(&collision,220,(uintptr_t)arg);
    return NULL;
}
static void enqueue_collision(void) {
    pthread_t thread;
    assert(!pthread_create(&thread,NULL,producer,(void*)(uintptr_t)7));
    assert(!pthread_join(thread,NULL));
}
static void run_one(wws_worker *w,uint32_t idx,mgr_state *m,const qjob *q,enum service_path path){
    assert(!t_next_valid && n<120);
    assert(q->index==served[m==&collision]++);
    if(path==REDIRECT_PATH) {
        assert(idx==0 && q->module==220 && !t_pop_next && m==&collision);
    }
    stream[n++]=m==&edge?'E':path==REDIRECT_PATH?'C':'P';
    if(n==1 && (late==1 || late==3)) enqueue_collision();
    job_done(m,q,n==1 && late==3);
    if(n==1 && late==2) {
        assert(t_next_valid && t_next.module==223);
        enqueue_collision();
    }
}
"""
unit+=body('static void* pool_main(', '/* ---- helping:')
unit+=r"""
static void check(const char *flag, unsigned arrival, int demand, int peer, int mixed, const char *expected) {
    assert(!s_collision_hint && !edge.running && !collision.running);
    memset(&collision,0,sizeof collision);
    memset(&edge,0,sizeof edge);
    memset(stream,0,sizeof stream);
    n=served[0]=served[1]=0;
    late=arrival;
    s_pool_state[1]=peer ? 221 : 224;
    s_pool_state[2]=224;
    assert(!setenv("PS3_WWS_220_FINISH",flag,1));
    fill(&edge,223,1);
    fill(&edge,mixed ? 204 : 223,1);
    if (demand) {
        edge.want_n=1;
        edge.want_slot=1;
        edge.want_below=2;
    }
    if (!arrival) enqueue_collision();
    pthread_t worker;
    assert(!pthread_create(&worker,NULL,pool_main,NULL));
    assert(!pthread_join(worker,NULL));
    printf("observed %s expected %s\n",stream,expected);
    assert(!strcmp(stream,expected));
    assert(!s_collision_hint && !edge.running && !collision.running);
    assert(collision.s[1].k==7 && edge.s[1].k==2);
}
int main(void){
    setbuf(stdout,NULL);
    assert(!setenv("PS3_WWS_220_EDGE_TURN","1",1));
    check("0",1,0,0,0,"EECCCCPPP");
    check("11",1,0,0,0,"EECCCCPPP");
    check("1",1,0,0,0,"ECCCCEPPP");
    check("1",2,0,0,0,"EECCCCPPP");
    check("1",3,0,0,0,"EECCCCPPP");
    check("1",1,1,0,0,"EECCCCPPP");
    check("1",1,0,1,0,"EEPPPPPPP");
    check("1",1,0,0,1,"EEPPPPPPP");
    check("1",0,0,0,0,"ECCCCEPPP");
    return 0;
}
"""
with tempfile.TemporaryDirectory() as work:
    test = Path(work)/'finish.c'
    test.write_text(unit)
    executable = test.with_suffix('')
    subprocess.run(['cc','-O2','-Wall','-Werror','-Wno-unused-variable',
                    '-Wno-unused-function','-pthread','-I'+str(src),test,'-o',executable], check=True)
    subprocess.run([executable],cwd=work,timeout=10,check=True)
