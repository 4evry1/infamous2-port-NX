#include <hz_mission.h>
#include <hz_pose_trace.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

/* One game-clock writer. Renderer and heartbeat never wait for it.
 * Batch and crop retire independently, so each carries its own frame. */
static struct {
    atomic_uint mode, sequence, frame, ms, world, ui, paused, valid, request;
    atomic_int x, y, z;
    atomic_uint launches, launch_frame, movies, replacements, failures;
    _Atomic uint64_t batch, image;
    unsigned last_near, last_request;
    int armed, sampled;
} mission_trace;

void hz_mission_configure(const char *setting)
{
    atomic_store(&mission_trace.mode, !setting ? 0u : !strcmp(setting,"1") ? 2u :
                 !strcmp(setting,"log") ? 1u : 0u);
}

int hz_mission_enabled(void)
{
    return atomic_load(&mission_trace.mode) != 0;
}

void hz_mission_world(unsigned frame, unsigned ms, unsigned world, unsigned ui, int paused,
                      int valid, int x, int y, int z)
{
    const unsigned capture_tail_ms = 45000, sample_period_ms = 250;
    atomic_fetch_add(&mission_trace.sequence,1);
    mission_trace.frame=frame;
    mission_trace.ms=ms;
    mission_trace.world=world;
    mission_trace.ui=ui;
    mission_trace.paused=paused;
    mission_trace.valid=valid;
    mission_trace.x=x;
    mission_trace.y=y;
    mission_trace.z=z;
    atomic_fetch_add(&mission_trace.sequence,1);
    if (mission_trace.mode != 2 || !frame) return;
    /* Covers the observed starts in run 240/transition.tsv, including
     * variable approaches. Keep sampling if the player disappears on load. */
    if (valid && x>=-29350 && x<=-26550 && y>=-30480 && y<=-27680 && z>=1800 && z<=3200) {
        mission_trace.armed=1;
        mission_trace.last_near=ms;
    }
    if (ms-mission_trace.last_near > capture_tail_ms) mission_trace.armed=0;
    if (mission_trace.armed && (!mission_trace.sampled || ms-mission_trace.last_request >= sample_period_ms)) {
        mission_trace.sampled=1;
        mission_trace.last_request=ms;
        mission_trace.request=frame;
    }
}

int hz_mission_render(unsigned frame, unsigned batch_draws)
{
    if (!hz_mission_enabled() || !frame) return 0;
    mission_trace.batch=((uint64_t)frame<<32)|batch_draws;
    return mission_trace.request == frame && atomic_compare_exchange_strong(&mission_trace.request,&frame,0u);
}

void hz_mission_image(unsigned frame, const unsigned char *rgba)
{
    unsigned total=0, lit=0;
    for (unsigned i=0; i<HZ_POSE_PIXELS; ++i,rgba+=4) {
        const unsigned luma=(77u*rgba[0]+150u*rgba[1]+29u*rgba[2])>>8;
        total+=luma;
        lit+=luma>16;
    }
    mission_trace.image=((uint64_t)frame<<32)|((total/HZ_POSE_PIXELS)<<8)|(100u*lit/HZ_POSE_PIXELS);
}

void hz_mission_state_start(void)
{
    if (!hz_mission_enabled()) return;
    mission_trace.launch_frame=mission_trace.frame;
    atomic_fetch_add(&mission_trace.launches,1);
}

void hz_mission_movie(int substituted, int failed)
{
    if (substituted) atomic_fetch_add(&mission_trace.replacements,1);
    if (failed) atomic_fetch_add(&mission_trace.failures,1);
    atomic_fetch_add(&mission_trace.movies,1);
}

void hz_mission_format(char *line, size_t capacity)
{
    if (!capacity) return;
    line[0]=0;
    if (!hz_mission_enabled()) return;
    const unsigned seq=mission_trace.sequence;
    const unsigned frame=mission_trace.frame, ms=mission_trace.ms;
    const unsigned world=mission_trace.world, ui=mission_trace.ui;
    const unsigned paused=mission_trace.paused, valid=mission_trace.valid;
    const int x=mission_trace.x, y=mission_trace.y, z=mission_trace.z;
    if ((seq&1u) || seq!=mission_trace.sequence) {
        snprintf(line,capacity," | mission updating");
        return;
    }
    const uint64_t batch=mission_trace.batch, image=mission_trace.image;
    snprintf(line,capacity," | mission f=%u ms=%u n=%u/%u paused=%u xyz=%u/%d/%d/%d"
             " state=%u/%u bik=%u/%u/%u batch=%u/%u image=%u/%u/%u",
             frame,ms,world,ui,paused,valid,x,y,z,
             (unsigned)mission_trace.launches,(unsigned)mission_trace.launch_frame,
             (unsigned)mission_trace.movies,(unsigned)mission_trace.replacements,(unsigned)mission_trace.failures,
             (unsigned)(batch>>32),(unsigned)batch,(unsigned)(image>>32),((unsigned)image>>8)&255u,(unsigned)image&255u);
}
