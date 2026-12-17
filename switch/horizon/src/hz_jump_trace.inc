#include <hz_jump_trace.h>
enum { HZ_JUMP_WINDOW = 6 };
typedef struct { unsigned event, frame, stages, skill; } hz_jump_press;
static hz_jump_press jump_press;
static atomic_flag jump_lock = ATOMIC_FLAG_INIT;
static atomic_uint jump_armed;
static _Thread_local unsigned jump_packet_event;
int hz_jump_enabled;
static void jump_forget_packet(void) { jump_packet_event = 0; }

static void jump_lock_enter(void) {
    while (atomic_flag_test_and_set_explicit(&jump_lock,memory_order_acquire)) {}
}
static void jump_lock_leave(void) { atomic_flag_clear_explicit(&jump_lock,memory_order_release); }
#include "hz_jump_flow.inc"

void hz_jump_configure(const char *setting) {
    hz_jump_enabled = hz_input_enabled() && setting && !strcmp(setting,"1");
}
void hz_jump_arm(unsigned event) {
    jump_lock_enter();
    jump_press=(hz_jump_press){event,(unsigned)(hz_input_stamp()>>32),0,0};
    jump_packet_event=event;
    if (hz_flow_enabled) flow_arm(event);
    if (hz_pose_enabled()) atomic_store(&pose_press,((uint64_t)jump_press.frame<<32)|event);
    atomic_store_explicit(&jump_armed,event,memory_order_release);
    jump_lock_leave();
}
void hz_jump_cancel(void) {
    jump_lock_enter();
    atomic_store(&flow_watch,0);
    if (hz_pose_enabled()) atomic_store(&pose_press,0);
    atomic_store_explicit(&jump_armed,0,memory_order_release);
    jump_lock_leave();
}
int hz_jump_active(void) {
    if (!hz_jump_enabled || !atomic_load_explicit(&jump_armed,memory_order_acquire)) return 0;
    jump_lock_enter();
    if ((unsigned)(hz_input_stamp()>>32)-jump_press.frame>HZ_JUMP_WINDOW)
        atomic_store_explicit(&jump_armed,0,memory_order_release);
    unsigned active=atomic_load_explicit(&jump_armed,memory_order_relaxed);
    jump_lock_leave();
    return active!=0;
}
static int jump_record(enum hz_jump_stage stage, unsigned skill, unsigned pc, unsigned value,
                       unsigned expected_event) {
    static const char *names[]={"guest-cross-read","skill-request","skill-bind","skill-update",
                                "skill-dispatch","skill-return"};
    if (!hz_jump_enabled || !expected_event || (unsigned)stage > HZ_JUMP_RETURN) return 0;
    jump_lock_enter();
    unsigned frame=(unsigned)(hz_input_stamp()>>32);
    unsigned bit=1u<<stage;
    int valid=atomic_load_explicit(&jump_armed,memory_order_relaxed)==expected_event &&
              jump_press.event==expected_event && frame-jump_press.frame<=HZ_JUMP_WINDOW &&
              !hz_input_paused() && !(jump_press.stages&bit);
    if (stage!=HZ_JUMP_READ) valid=valid && (jump_press.stages&(1u<<HZ_JUMP_READ));
    if (stage==HZ_JUMP_UPDATE || stage==HZ_JUMP_DISPATCH || stage==HZ_JUMP_RETURN)
        valid=valid && skill && jump_press.skill==skill;
    if (stage==HZ_JUMP_BIND) valid=valid && skill && (jump_press.stages&(1u<<HZ_JUMP_REQUEST));
    if (stage==HZ_JUMP_RETURN) valid=valid && (jump_press.stages&(1u<<HZ_JUMP_DISPATCH));
    uint64_t ns=0;
    if (valid) {
        jump_press.stages|=bit;
        if (stage==HZ_JUMP_BIND) jump_press.skill=skill;
        if (hz_flow_enabled && stage==HZ_JUMP_BIND) atomic_store(&flow_owner,value);
        if (hz_flow_enabled && stage==HZ_JUMP_DISPATCH && flow_current &&
            flow_current->event==expected_event)
            atomic_store(&flow_root,flow_current->object);
        ns=hz_input_now_ns();
    }
    jump_lock_leave();
    if (valid) fprintf(stderr,"[jump] e=%u last_flip=%u mono=%llu stage=%s pc=%08x skill=%08x value=%x\n",
                       expected_event,frame,(unsigned long long)ns,names[stage],pc,skill,value);
    return valid;
}
int hz_jump_mark(enum hz_jump_stage stage, unsigned skill, unsigned pc, unsigned value) {
    return jump_record(stage,skill,pc,value,atomic_load_explicit(&jump_armed,memory_order_acquire));
}
unsigned hz_jump_dispatch(unsigned skill, unsigned target) {
    const unsigned event=atomic_load_explicit(&jump_armed,memory_order_acquire);
    return jump_record(HZ_JUMP_DISPATCH,skill,0x0030d614u,target,event) ? event : 0;
}
int hz_jump_return(unsigned event, unsigned skill, unsigned state) {
    return jump_record(HZ_JUMP_RETURN,skill,0x0030d618u,state,event);
}
void hz_jump_guest_read(unsigned port, unsigned raw, unsigned mask, unsigned mapping_index) {
    if (port || !(raw & mask & 0x40u) || !jump_packet_event) return;
    jump_record(HZ_JUMP_READ,0,0x001994d0u,mapping_index,jump_packet_event);
    jump_packet_event=0;
}
