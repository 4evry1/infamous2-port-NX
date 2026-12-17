#include <hz_menu_trace.h>

/* Follow only an edge consumed on the same thread and packet as cellPadGetData.
 * State stores on other threads are time-correlated candidates, never a reason
 * to retain a guest object pointer or to change its contents. */
enum { MENU_UP=16, MENU_DOWN=64, MENU_WINDOW=6 };
int hz_menu_enabled;
static atomic_uint menu_armed;
static atomic_flag menu_lock = ATOMIC_FLAG_INIT;
static _Thread_local unsigned menu_packet_event;
static struct menu_press {
    unsigned event, direction, first_flip, last_flip, consumed;
    unsigned count[HZ_MENU_WIDGET+1];
} menu_press;

static void menu_enter(void) {
    while (atomic_flag_test_and_set_explicit(&menu_lock,memory_order_acquire)) {}
}
static void menu_leave(void) { atomic_flag_clear_explicit(&menu_lock,memory_order_release); }

void hz_menu_configure(const char *setting) {
    hz_menu_enabled = hz_input_enabled() && setting && !strcmp(setting,"1");
}
int hz_menu_active(void) {
    return hz_menu_enabled && atomic_load_explicit(&menu_armed,memory_order_acquire)!=0;
}
static void menu_frame(unsigned frame, int paused) {
    if (!hz_menu_active()) return;
    menu_enter();
    if (!paused || frame-menu_press.first_flip > MENU_WINDOW)
        atomic_store_explicit(&menu_armed,0,memory_order_release);
    menu_leave();
}
static void menu_packet(unsigned event, unsigned rises) {
    unsigned direction = rises & (MENU_UP|MENU_DOWN);
    if (!hz_input_paused() || (direction!=MENU_UP && direction!=MENU_DOWN)) return;
    menu_enter();
    unsigned frame=(unsigned)(hz_input_stamp()>>32);
    menu_press=(struct menu_press){.event=event,.direction=direction,.first_flip=frame,.last_flip=frame};
    menu_packet_event=event;
    atomic_store_explicit(&menu_armed,event,memory_order_release);
    menu_leave();
}
static int menu_record(unsigned event, enum hz_menu_stage stage, unsigned pc, unsigned object,
                       unsigned a, unsigned b) {
    static const char *names[]={"guest-read","stick-map","menu-34c","index-344","widget-344"};
    static const unsigned limit[]={1,1,2,2,4};
    if (!event || (unsigned)stage>HZ_MENU_WIDGET) return 0;
    menu_enter();
    unsigned frame=(unsigned)(hz_input_stamp()>>32);
    unsigned dir=menu_press.direction;
    int valid=event==atomic_load_explicit(&menu_armed,memory_order_relaxed) &&
              event==menu_press.event && hz_input_paused() && frame-menu_press.first_flip<=MENU_WINDOW;
    if (stage==HZ_MENU_READ) {
        unsigned raw=(b & (MENU_UP|MENU_DOWN)) | (a<=64 ? MENU_UP : a>=192 ? MENU_DOWN : 0);
        valid=valid && !menu_press.consumed && (raw & dir);
    } else valid=valid && menu_press.consumed;
    if (valid && menu_press.last_flip!=frame) {
        memset(menu_press.count,0,sizeof(menu_press.count));
        menu_press.last_flip=frame;
    }
    valid=valid && menu_press.count[stage]<limit[stage];
    uint64_t ns=0;
    if (valid) {
        ++menu_press.count[stage];
        menu_press.consumed=1;
        ns=hz_input_now_ns();
    }
    menu_leave();
    if (valid) fprintf(stderr,"[menu] e=%u last_flip=%u mono=%llu dir=%s stage=%s pc=%08x obj=%08x a=%08x b=%08x\n",
        event,frame,(unsigned long long)ns,dir==MENU_UP?"up":"down",names[stage],pc,object,a,b);
    return valid;
}
int hz_menu_read(unsigned port, unsigned pc, unsigned ly, unsigned digital) {
    return !port && menu_record(menu_packet_event,HZ_MENU_READ,pc,0,ly,digital);
}
int hz_menu_mark(enum hz_menu_stage stage, unsigned pc, unsigned object, unsigned a, unsigned b) {
    return stage!=HZ_MENU_READ && menu_record(atomic_load_explicit(&menu_armed,memory_order_acquire),
                                              stage,pc,object,a,b);
}
