/* Configured before guest and renderer threads start. Published frame/event
 * pairs are immutable until the next real guest flip. */
#include <hz_input_probe.h>
#include <hz_jump_trace.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static int input_enabled;
static int input_overlay;
static atomic_uint_fast64_t input_packet_state, input_frame_stamp;
static atomic_int input_paused, input_capture;

uint64_t hz_input_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void hz_input_configure(const char *setting)
{
    input_overlay = setting && !strcmp(setting, "1");
    input_enabled = input_overlay || (setting && !strcmp(setting, "log"));
}

static int action_enabled;
static int direct_enabled;
enum { ACTION_CROSS = 0x4000u };
static atomic_int direct_tag;
static atomic_uint action_buttons, action_pending;
static atomic_int action_present_real;

void hz_action_configure(const char *setting)
{
    action_enabled = setting && !strcmp(setting, "1");
}
void hz_direct_configure(const char *setting)
{
    direct_enabled = action_enabled && setting && !strcmp(setting, "1");
}
int hz_action_direct_frame(void)
{
    /* A packet can arrive just after the source frame stamp, while the
     * previous pose is still waiting for its turn in the presenter. */
    return direct_enabled && !hz_input_paused() &&
        (atomic_load(&direct_tag) || (atomic_load(&action_pending) & ACTION_CROSS));
}

int hz_input_updates_enabled(void) { return input_enabled || action_enabled; }
int hz_action_real_frame(void) { return atomic_load(&action_present_real); }

int hz_input_enabled(void) { return input_enabled; }
int hz_input_overlay_enabled(void) { return input_overlay; }
int hz_input_paused(void) { return atomic_load(&input_paused); }
int hz_input_take_capture(void) { return atomic_exchange(&input_capture, 0); }
uint64_t hz_input_stamp(void) { return atomic_load(&input_frame_stamp); }
static void jump_forget_packet(void);
#include "hz_menu_trace.inc"
#include "hz_pose_trace.inc"

/* Paused game clocks also occur during loads. Only a START edge from a
 * running clock may open a session. The high word is the pending flip + 1,
 * cleared by the first paused flip. A cancelled request cannot be revived. */
static int pause_enabled;
static atomic_uint_fast64_t pause_request;
void hz_pause_configure(const char *setting)
{
    pause_enabled = input_enabled && setting && !strcmp(setting,"1");
    atomic_store(&pause_request,0);
}
unsigned hz_pause_epoch(void)
{
    if (!pause_enabled) return 0;
    const uint_fast64_t r=atomic_load(&pause_request);
    return r>>32 ? 0 : (unsigned)r;
}
static void pause_confirm(unsigned frame, int paused)
{
    uint_fast64_t old=atomic_load(&pause_request);
    if (!old) return;
    const unsigned start=(unsigned)(old>>32);
    if (start && frame+1-start<=8 && !paused) return;
    const uint_fast64_t next=paused && (!start || frame+1-start<=8) ? (unsigned)old : 0;
    if (old!=next) atomic_compare_exchange_strong(&pause_request,&old,next);
}

void hz_input_packet(unsigned buttons, unsigned left_y)
{
    if (action_enabled) {
        /* The upper digital byte holds the four face and four shoulder buttons. */
        const unsigned actions = buttons & 0xff00u;
        const unsigned old_actions = atomic_exchange(&action_buttons, actions);
        if ((actions & ~old_actions) && !hz_input_paused())
            atomic_fetch_or(&action_pending, actions & ~old_actions);
    }
    if (!input_enabled) return;
    if (hz_jump_enabled) jump_forget_packet();
    if (hz_menu_enabled) menu_packet_event=0;
    enum { CROSS = 1u << 14, START = 8, UP = 16, DOWN = 64, L3 = 2 };
    const unsigned other=buttons & (0xffffu ^ (UP | DOWN | START));
    if (pause_enabled && other && atomic_load(&pause_request)) atomic_store(&pause_request,0);
    unsigned keys = buttons & (CROSS | START | UP | DOWN | L3);
    if (left_y <= 64) keys |= UP;
    if (left_y >= 192) keys |= DOWN;
    uint_fast64_t old = atomic_load(&input_packet_state);
    uint_fast64_t next;
    unsigned rises, id;
    uint64_t event_ns;
    do {
        if ((unsigned)(old & 0xffffu) == keys) return;
        rises = keys & ~(unsigned)old;
        id = (unsigned)(old >> 16) + !!(rises & ~L3);
        event_ns = (rises & ~L3) ? hz_input_now_ns() : 0;
        next = ((uint_fast64_t)id << 16) | keys;
    } while (!atomic_compare_exchange_weak(&input_packet_state, &old, next));
    if (pause_enabled && (rises & START)) {
        const uint64_t frame=(hz_input_stamp()>>32)+1;
        atomic_store(&pause_request, !other && !hz_input_paused() ? (frame<<32)|id : 0);
    }
    if (hz_menu_enabled) {
        if (rises & START) menu_frame(0,0);
        else menu_packet(id,rises);
    }
    if (hz_jump_enabled) {
        if (rises & START) hz_jump_cancel();
        else if ((rises & CROSS) && !hz_input_paused()) hz_jump_arm(id);
    }
    if ((rises & L3) && hz_input_paused()) atomic_store(&input_capture, 1);
    if (rises & ~L3)
        fprintf(stderr, "[input-event] id=%u mono=%llu buttons=%04x ly=%u rising=%04x\n",
                id, (unsigned long long)event_ns, buttons, left_y, rises & ~L3);
}

static void flow_flip(unsigned frame);
void hz_input_frame(double game_clock_time, int paused)
{
    atomic_store(&input_paused, paused);
    if (hz_jump_enabled && paused && hz_jump_active()) hz_jump_cancel();
    if (paused && hz_pose_enabled()) atomic_store(&pose_press,0);
    if (action_enabled) {
        /* Run 229 showed the jump pose on the frame after the first event tag. */
        enum { ACTION_RESPONSE_FRAMES = 2 };
        static unsigned remaining;
        const unsigned pressed = atomic_exchange(&action_pending, 0);
        if (direct_enabled) atomic_store(&direct_tag, !paused && (pressed & ACTION_CROSS));
        if (paused) remaining = 0;
        else if (pressed) remaining = ACTION_RESPONSE_FRAMES;
        atomic_store(&action_present_real, remaining != 0);
        if (remaining) --remaining;
    }
    if (!input_enabled) return;
    const unsigned frame = (unsigned)(hz_input_stamp() >> 32) + 1;
    const unsigned event = (unsigned)(atomic_load(&input_packet_state) >> 16);
    atomic_store(&input_frame_stamp, ((uint64_t)frame << 32) | event);
    if (hz_flow_enabled) flow_flip(frame);
    if (pause_enabled) pause_confirm(frame,paused);
    menu_frame(frame,paused);
    fprintf(stderr, "[input-frame] f=%u e=%u mono=%llu gclock=%.6f pause=%d\n",
            frame, event, (unsigned long long)hz_input_now_ns(), game_clock_time, paused);
}

void hz_input_queue(const char *phase, uint64_t start_ns, int result)
{
    hz_input_queue_image(phase,start_ns,result,UINT32_MAX);
}
void hz_input_queue_image(const char *phase, uint64_t start_ns, int result, unsigned image)
{
    const uint64_t end_ns = hz_input_now_ns();
    const uint64_t stamp = hz_input_stamp();
    fprintf(stderr, "[input-queue] f=%u e=%u phase=%s begin=%llu end=%llu result=%d image=%u\n",
            (unsigned)(stamp >> 32), (unsigned)stamp, phase,
            (unsigned long long)start_ns, (unsigned long long)end_ns, result,image);
}

#include "hz_jump_trace.inc"
