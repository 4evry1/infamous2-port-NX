/* Cumulative, sampled at the existing WWS reporting cadence. Queue age ends
 * at execution start. Worker state samples are observations, not idle times. */
enum service_path { POOL_PATH, REDIRECT_PATH, HELPER_PATH, PATH_COUNT };
typedef struct { uint64_t jobs, run_ns, age_ns; } job_service;
static job_service service_totals[2][PATH_COUNT];
static uint64_t helper_workers[5];

static void collision_workers(void)
{
    for (int w=0; w<s_threads && w<POOL_MAX; ++w) {
        unsigned state=LD(s_pool_state[w]);
        unsigned kind=!state ? 0 : state==221 ? 1 : state==219 ? 2 : state==224 ? 3 : 4;
        __atomic_add_fetch(&helper_workers[kind],1,__ATOMIC_RELAXED);
    }
}

static void service_note(int module, enum service_path path, uint64_t run, uint64_t age)
{
    job_service *s=&service_totals[module==220][path];
    __atomic_add_fetch(&s->jobs,1,__ATOMIC_RELAXED);
    __atomic_add_fetch(&s->run_ns,run,__ATOMIC_RELAXED);
    __atomic_add_fetch(&s->age_ns,age,__ATOMIC_RELAXED);
}

static void service_report(uint64_t now)
{
    unsigned frame=0;
#ifdef __SWITCH__
    frame=(unsigned)(hz_input_stamp()>>32);
#endif
    for (int i=0; i<2; ++i) {
        job_service *p=service_totals[i];
#define SERVICE_TRIPLE(j) (unsigned long long)LD(p[j].jobs), (unsigned long long)(LD(p[j].run_ns)/1000), (unsigned long long)(LD(p[j].age_ns)/1000)
        fprintf(stderr,"[wws-service] f=%u tick_ns=%llu module=%u assist=%d pool=%llu/%llu/%llu redirect=%llu/%llu/%llu helper=%llu/%llu/%llu\n",
            frame,(unsigned long long)now,i ? 220u : 218u,s_collision_assist,
            SERVICE_TRIPLE(POOL_PATH),SERVICE_TRIPLE(REDIRECT_PATH),SERVICE_TRIPLE(HELPER_PATH));
#undef SERVICE_TRIPLE
    }
    fprintf(stderr,"[wws-at-help220] f=%u tick_ns=%llu idle=%llu collision=%llu anim=%llu edge=%llu other=%llu\n",
        frame,(unsigned long long)now,(unsigned long long)LD(helper_workers[0]),(unsigned long long)LD(helper_workers[1]),
        (unsigned long long)LD(helper_workers[2]),(unsigned long long)LD(helper_workers[3]),(unsigned long long)LD(helper_workers[4]));
}
