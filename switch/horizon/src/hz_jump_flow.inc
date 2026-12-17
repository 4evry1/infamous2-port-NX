/* Same event lifetime and lock as the input probe. Counts 218 service on the
 * calling thread separately from global activity. Queued work can predate CROSS. */
int hz_flow_enabled;
static _Thread_local hz_flow_scope *flow_current;
static _Thread_local unsigned flow_update_event;
static _Thread_local unsigned flow_claims, flow_done;
static atomic_uint flow_total_claims, flow_total_done;
static atomic_uint flow_watch, flow_owner, flow_root;
static unsigned flow_render_frame, flow_update_bits, flow_update_frame;
#include "hz_pose_link.inc"

void hz_flow_configure(const char *setting)
{
    hz_flow_enabled = hz_jump_enabled && setting && !strcmp(setting, "1");
    link_configure();
}

static void flow_arm(unsigned event)
{
    atomic_store(&flow_watch, 0);
    atomic_store(&flow_owner, 0);
    atomic_store(&flow_root, 0);
    flow_render_frame = flow_update_frame = ~0u;
    flow_update_bits = 0;
    atomic_store(&flow_watch, event);
}

int hz_flow_watching(void)
{
    return hz_flow_enabled && atomic_load_explicit(&flow_watch, memory_order_acquire);
}

void hz_flow_job(int completed)
{
    if (!hz_flow_watching()) return;
    if (completed) {
        ++flow_done;
        atomic_fetch_add_explicit(&flow_total_done, 1, memory_order_relaxed);
    } else {
        ++flow_claims;
        atomic_fetch_add_explicit(&flow_total_claims, 1, memory_order_relaxed);
    }
}

static int flow_valid(unsigned event, unsigned frame)
{
    return event && event == jump_press.event && event == atomic_load(&flow_watch) &&
           frame - jump_press.frame <= HZ_JUMP_WINDOW && !hz_input_paused();
}

void hz_flow_enter(hz_flow_scope *scope, unsigned object)
{
    *scope = (hz_flow_scope){flow_current, object, atomic_load(&flow_watch),
        (unsigned)(hz_input_stamp() >> 32), flow_claims, flow_done, hz_input_now_ns()};
    flow_current = scope;
}

void hz_flow_leave(hz_flow_scope *scope)
{
    flow_current = scope->parent;
    if (!scope->object || (scope->object != atomic_load(&flow_owner) &&
                           scope->object != atomic_load(&flow_root))) return;
    const uint64_t end = hz_input_now_ns();
    jump_lock_enter();
    const int valid = flow_valid(scope->event, scope->frame);
    const int owner = scope->object == atomic_load(&flow_owner);
    jump_lock_leave();
    if (valid) fprintf(stderr, "[jump-root] e=%u last_flip=%u object=%08x player=%d begin=%llu end=%llu local_claim218=%u local_done218=%u\n",
        scope->event,scope->frame,scope->object,owner,(unsigned long long)scope->start,(unsigned long long)end,
        flow_claims-scope->claims,flow_done-scope->done);
}

static void flow_point(const char *stage, unsigned event, unsigned frame, unsigned state)
{
    fprintf(stderr, "[jump-flow] e=%u last_flip=%u mono=%llu stage=%s state=%u claim218=%u done218=%u\n",
        event,frame,(unsigned long long)hz_input_now_ns(),stage,state,
        atomic_load(&flow_total_claims),atomic_load(&flow_total_done));
}

void hz_flow_update(unsigned skill, unsigned state, int returned)
{
    if (!hz_flow_watching() || !skill) return;
    jump_lock_enter();
    unsigned event = jump_press.event, frame = (unsigned)(hz_input_stamp() >> 32);
    if (frame != flow_update_frame) {
        flow_update_frame = frame;
        flow_update_bits = 0;
    }
    const unsigned bit = returned ? 2 : 1;
    const int valid = flow_valid(event,frame) && jump_press.skill==skill &&
                      (!returned || (flow_update_event==event && (flow_update_bits & 1))) &&
                      (jump_press.stages & (1u<<HZ_JUMP_DISPATCH)) && !(flow_update_bits & bit);
    if (valid && !returned) flow_update_event=event;
    if (valid) flow_update_bits |= bit;
    jump_lock_leave();
    if (valid) flow_point(returned ? "update-out" : "update-in", event, frame, state);
}

void hz_flow_render(void)
{
    if (!hz_flow_watching()) return;
    const unsigned frame = (unsigned)(hz_input_stamp() >> 32);
    jump_lock_enter();
    const unsigned event = jump_press.event;
    const int valid = flow_valid(event,frame) && flow_render_frame != frame;
    if (valid) flow_render_frame = frame;
    jump_lock_leave();
    if (valid) flow_point("draw",event,frame,0);
}

static void flow_flip(unsigned frame)
{
    if (!hz_flow_watching()) return;
    jump_lock_enter();
    const unsigned event = jump_press.event;
    int valid = flow_valid(event,frame);
    if (!valid) atomic_store(&flow_watch,0);
    jump_lock_leave();
    if (valid) flow_point("flip",event,frame,0);
}
