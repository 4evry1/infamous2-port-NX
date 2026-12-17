#!/usr/bin/env python3
"""vk_edge_glue_check.py [video-dir]: ties the --edge model in test_vk_threaded.c to the real code.

The Edge harness (test_vk_threaded --edge) runs the real vk_edge_gpu.inc and the real recorder, but the backend's own glue
(the draw body, the flush, the two presents, the arena's destruction, the frame-slot advance) is a model of rsx_vulkan_backend.c:
that file needs a whole driver and cannot be linked into a host test. This script checks, in the real source, the few orderings
the model relies on, so a later edit of the backend that breaks one of them fails here rather than only on the console.
Each check is a list of patterns that must occur in one function, in this order. Exit 0 when all hold."""
import os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
V = sys.argv[1] if len(sys.argv) > 1 else os.path.dirname(HERE)
BACKEND = os.path.join(V, 'rsx_vulkan_backend.c')
INC = os.path.join(V, 'vk_edge_gpu.inc')
REC = os.path.join(V, 'vk_threaded_rec.h')
BE = os.path.join(V, 'vk_threaded_be.h')
failed = 0


def load(p):
    with open(p, encoding='utf8') as f:
        return f.read()


def body(src, name):
    """the text of the function `name` (a definition: the line starts with `static` and the name is followed by `(`)"""
    m = re.search(r'^static[^\n;]*?\b' + re.escape(name) + r'\s*\([^;{]*?\)\s*\n?\{', src, re.M)
    if not m:
        return None
    i = m.end() - 1
    depth = 0
    j = i
    while j < len(src):
        c = src[j]
        if c == '{':
            depth += 1
        elif c == '}':
            depth -= 1
            if depth == 0:
                return src[i:j + 1]
        j += 1
    return None


def strip_comments(s):
    s = re.sub(r'/\*.*?\*/', ' ', s, flags=re.S)
    return re.sub(r'//[^\n]*', ' ', s)


def order(label, text, pats, absent=()):
    global failed
    if text is None:
        print(f'FAIL {label}: the function was not found')
        failed += 1
        return
    t = strip_comments(text)
    pos = 0
    for p in pats:
        m = re.compile(p, re.S).search(t, pos)
        if not m:
            print(f'FAIL {label}: pattern not found after position {pos}: {p}')
            failed += 1
            return
        pos = m.end()
    for p in absent:
        if re.search(p, t, re.S):
            print(f'FAIL {label}: must not contain: {p}')
            failed += 1
            return
    print(f'ok   {label}')


def has(label, src, pat, count=None):
    global failed
    n = len(re.findall(pat, strip_comments(src), re.S))
    good = n >= 1 if count is None else n == count
    print(('ok   ' if good else 'FAIL ') + label + ('' if good else f' ({n} matches of {pat})'))
    if not good:
        failed += 1


bk = load(BACKEND)
inc = load(INC)
rec = load(REC)
be = load(BE)

# --- the mid-frame flush and the synchronous present: the Edge command buffer is recorded after the frame's End and goes first
order('vk_submit_and_wait_at: End, then vk_eg_pre, the eg command buffer first, then the submit and the wait', body(bk, 'vk_submit_and_wait_at'),
      [r'pvkEndCommandBuffer\(s_vk\.cmd\)', r'eg_cbs\[2\]\s*=\s*\{\s*vk_eg_pre\(\)\s*,\s*s_vk\.cmd\s*\}',
       r'eg_cbs\[0\]\s*\)\s*\{\s*si\.commandBufferCount\s*=\s*2;\s*si\.pCommandBuffers\s*=\s*eg_cbs', r'pvkQueueSubmit', r'pvkWaitForFences'])
order('vk_present_window_body: End, then vk_eg_pre, the eg command buffer first, then the submit', body(bk, 'vk_present_window_body'),
      [r'pvkEndCommandBuffer\(s_vk\.cmd\)', r'eg_cbs\[2\]\s*=\s*\{\s*vk_eg_pre\(\)\s*,\s*s_vk\.cmd\s*\}',
       r'eg_cbs\[0\]\s*\)\s*\{\s*si\.commandBufferCount\s*=\s*2;\s*si\.pCommandBuffers\s*=\s*eg_cbs', r'pvkQueueSubmit'])

# --- the asynchronous present: vk_eg_pre on the producer, before the present record; the handle travels in the record; the
#     worker's submit takes it first and never calls vk_eg_pre; the producer waits for the slot's previous present, then advances
order('vk_present_async: the batch closed, vk_eg_pre, tq_alloc(TQ_PRESENT), p->eg, commit, fallback gets eg, present wait, advance',
      body(bk, 'vk_present_async'),
      [r'vk_begin\(\)', r'vk_barrier_image', r'const VkCommandBuffer eg\s*=\s*vk_eg_pre\(\)', r'tq_alloc\(TQ_PRESENT', r'p->eg\s*=\s*eg',
       r'tq_commit\(', r'vk_present_finish\([^;]*hold,\s*eg\)', r'vk_tq_present_wait\(s_tq_pres_sent\s*-\s*\(p\s*\?\s*1u\s*:\s*0u\)\)',
       r's_tq_nodrain,\s*1,', r'vk_fif_advance\(\)', r's_tq_nodrain,\s*0,'])
order('vk_present_finish: End, then the eg command buffer first, then the submit; no vk_eg_pre on the worker', body(bk, 'vk_present_finish'),
      [r'pvkEndCommandBuffer\(cmd\)', r'eg_cbs\[2\]\s*=\s*\{\s*eg,\s*cmd\s*\}', r'if\s*\(eg\)\s*\{\s*si\.commandBufferCount\s*=\s*2;\s*si\.pCommandBuffers\s*=\s*eg_cbs',
       r'pvkQueueSubmit'], absent=[r'vk_eg_pre'])
order('vk_present_exec: the record\'s eg is passed on', body(bk, 'vk_present_exec'), [r'vk_present_finish\([^;]*r->hold[^;]*r->eg\)'])
has('vk_eg_pre is called at exactly three places: the mid-frame flush, the synchronous present, vk_present_async', bk, r'vk_eg_pre\(\)', 3)

# --- the arena: its destruction tells vk_edge_gpu.inc, after the flush and the waits (vk_destroy_buffer) and before the new one
order('vk_batch_arena: destroy (flush + wait inside), then vk_eg_arena_gone, then the new buffer', body(bk, 'vk_batch_arena'),
      [r'vk_destroy_buffer\(b\)', r'b\s*==\s*&s_batch\.varena\)\s*vk_eg_arena_gone\(\)', r'vk_create_host_buffer\(b'])
order('vk_destroy_buffer: the batch is flushed, the other slot waited for, then destroyed', body(bk, 'vk_destroy_buffer'),
      [r's_batch\.recording\s*&&\s*b->buf\)\s*vk_batch_flush\(\)', r'vk_fif_wait_other\(\)', r'vk_destroy_idle_buffer\(b\)'])
order('vk_fif_wait_other: the present of the other slot is submitted before its fence is waited for', body(bk, 'vk_fif_wait_other'),
      [r'vk_tq_present_wait\(s_tq_pres_sent\)'])

# --- append the jobs before selecting which rows still need a CPU copy
has('batched vertex upload keeps the full copy fallback', bk,
    r'if\s*\(!__builtin_expect\(s_vkeg\.take\s*!=\s*0,\s*0\)\s*\|\|\s*!vk_edge_stage_vertices\(dst,\s*vertices,\s*voff,\s*vertex_count,\s*stride\)\)\s*vk_staging_copy\(dst,\s*vertices,\s*\(size_t\)vbytes\)', 1)
order('append before the partial fallback', body(bk, 'vk_edge_stage_vertices'),
      [r'if\s*\(vk_eg_append\(voff,\s*stride,\s*vertices\)\)\s*return 1', r'vk_edge_partial_copy\(', r'return 0'])
has('vk_eng_draw hands the pending jobs to the draw body (take = npend)', bk, r's_vkeg\.take\s*=\s*s_vkeg\.npend', 1)
order('vk_fif_advance: the slot\'s fence waited for, the batch completed, then vk_eg_frame', body(bk, 'vk_fif_advance'),
      [r's_fif_cur\s*=\s*in', r'pvkWaitForFences', r'vk_batch_completed\(\)', r'vk_eg_frame\(\)'])

# --- vk_edge_gpu.inc: the gate no longer names the recorder; the slot's recording
order('vk_eng_edge_jobs: no recording-worker gate', body(inc, 'vk_eng_edge_jobs'),
      [r's_vkeg\.on', r'vk_batch_on\(\)', r'vk_batch_shadow\(\)'], absent=[r's_tq\.'])
order('vk_eg_arena_gone: the current slot\'s binding-3 buffer forgotten', body(inc, 'vk_eg_arena_gone'),
      [r's_vkeg\.s\[s_fif_cur\]\.arena\s*=\s*VK_NULL_HANDLE'])
order('vk_eg_append: the current slot\'s jobs and groups, counters bumped after the bounds check', body(inc, 'vk_eg_append'),
      [r'vk_eg_slot\*\s*S\s*=\s*&s_vkeg\.s\[s_fif_cur\]', r'varena\.size', r'S->nj\+\+'])
order('vk_eg_pre: counters cleared first, binding 3 rewritten when the arena changed, raw entry points, one command buffer', body(inc, 'vk_eg_pre'),
      [r'S->nj\s*=\s*S->ng\s*=\s*0', r'S->arena\s*!=\s*s_batch\.varena\.buf', r'pvkUpdateDescriptorSets', r'S->arena\s*=\s*s_batch\.varena\.buf',
       r'\(pvkResetCommandBuffer\)\(S->cb', r'\(pvkBeginCommandBuffer\)\(S->cb', r'\(pvkCmdBindPipeline\)\(S->cb', r'\(pvkCmdBindDescriptorSets\)\(S->cb',
       r'\(pvkCmdPushConstants\)\(S->cb', r'\(pvkCmdDispatch\)\(S->cb', r'\(pvkCmdPipelineBarrier\)\(S->cb', r'\(pvkEndCommandBuffer\)\(S->cb', r'return S->cb'])
order('vk_eg_frame: the table\'s frame', body(inc, 'vk_eg_frame'), [r'spu_egpu_frame\(\)'])

# --- the recorder: the dispatch is a ring record, the present record carries the Edge command buffer, and the BT layer leaves
#     edge_jobs unset (the producer cannot judge the worker's arena)
has('TQ_FNS names vkCmdDispatch', rec, r'X\(vkCmdDispatch\)', 1)
has('TQ_DISPATCH exists in the record kinds and in the executor', rec, r'case\s+TQ_DISPATCH:\s*\{[^}]*rvkCmdDispatch\(cb,\s*r->a,\s*r->b,\s*r->c\)', 1)
has('the dispatch thunk records TQ_DISPATCH (and calls the driver only when no record is possible)', rec,
    r'tq_vkCmdDispatch\([^)]*\)\s*\{\s*u8\*\s*p\s*=\s*tq_alloc\(TQ_DISPATCH,\s*sizeof\(tq_draw\),\s*cb\);\s*if\s*\(!p\)\s*\{\s*rvkCmdDispatch\(cb,\s*x,\s*y,\s*z\);\s*return;\s*\}', 1)
has('tq_present_rec carries the Edge command buffer', rec, r'typedef struct \{[^}]*VkCommandBuffer eg;\s*\}\s*tq_present_rec', 1)
has('PS3RECOMP_VK_BT keeps edge_jobs unset', be, r's_bt_be\.edge_jobs\s*=\s*NULL', 1)
has('vk_tq_sync reads s_tq_nodrain with an atomic load (the producer stores it while the worker runs)', rec, r'__atomic_load_n\(&s_tq_nodrain,\s*__ATOMIC_RELAXED\)', 1)

print('GLUE_CHECK_OK' if not failed else f'GLUE_CHECK_FAIL {failed}')
sys.exit(1 if failed else 0)
