#include <switch.h>
#include <string.h>

#include "o2n/log.h"
#include "output.h"

/* Only the libnx service thread touches the session and submitted buffers. */
static AudioOutBuffer g_buffers[O2N_OUTPUT_BUFFERS];
static int16_t g_pcm[O2N_OUTPUT_BUFFERS][2 * O2N_OUTPUT_FRAMES] __attribute__((aligned(4096)));
static O2nOutputQueue g_queue;
static struct { uint64_t start, last, gap, frames; unsigned writes, empty, late, clip; } sf_audio;


static Result reap(void)
{
    while (g_queue.queued) {
        AudioOutBuffer *tag = NULL;
        u32 count = 0;
        Result rc = audoutGetReleasedAudioOutBuffer(&tag, &count);
        if (rc || !count) {
            return rc;
        }
        int i = 0;
        while (i < O2N_OUTPUT_BUFFERS && &g_buffers[i] != tag) {
            i++;
        }
        if (i == O2N_OUTPUT_BUFFERS || !g_queue.frames[i]) {
            return 0xa99;
        }
        o2n_output_release(&g_queue, i);
    }
    return 0;
}

uint32_t o2n_output_service(void *ctx)
{
    O2nOutputRequest *r = ctx;
    Result rc;
    switch (r->op) {
    case O2N_OUT_OPEN:
        rc = audoutInitialize();
        O2N_INFO("P316: audout acquire rc 0x%x",rc);
        if (rc) {
            return rc;
        }
        /* IAudioOut::RegisterBufferEvent returns another readable handle.
           The guest SDK owns this copy. libnx keeps its own event. */
        rc = serviceDispatch(audoutGetServiceSession_AudioOut(), 4,
                             .out_handle_attrs = {SfOutHandleAttr_HipcCopy},
                             .out_handles = &r->event);
        O2N_INFO("P316: audout RegisterBufferEvent rc 0x%x",rc);
        if (rc) {
            audoutExit();
            return rc;
        }
        g_queue = (O2nOutputQueue){.capacity = r->capacity};
        memset(&sf_audio,0,sizeof(sf_audio));
        break;
    case O2N_OUT_START:
        return audoutStartAudioOut();
    case O2N_OUT_STOP:
        return audoutStopAudioOut();
    case O2N_OUT_CLOSE:
        audoutExit();
        return 0;
    case O2N_OUT_PURGE: {
        bool flushed;
        rc = audoutFlushAudioOutBuffers(&flushed);
        if (rc) {
            return rc;
        }
        break;
    }
    case O2N_OUT_QUERY:
    case O2N_OUT_WRITE:
        break;
    }
    rc = reap();
    if (rc) {
        return rc;
    }
    if (r->op == O2N_OUT_WRITE) {
        int i = o2n_output_slot(&g_queue);
        if (i < 0 || !r->count || r->count > O2N_OUTPUT_FRAMES ||
            r->count > o2n_output_free(&g_queue)) {
            return 0xa99;
        }
        size_t bytes = r->count * 4;
        memcpy(g_pcm[i], r->samples, bytes);
        armDCacheFlush(g_pcm[i], bytes);
        g_buffers[i] = (AudioOutBuffer){.buffer = g_pcm[i], .buffer_size = sizeof(g_pcm[i]),
                                        .data_size = bytes};
        rc = audoutAppendAudioOutBuffer(&g_buffers[i]);
        if (rc) {
            return rc;
        }
        uint64_t now=armGetSystemTick();
        if (!sf_audio.start) sf_audio.start=now;
        if (sf_audio.last) {
            uint64_t gap=now-sf_audio.last;
            if (gap>sf_audio.gap) sf_audio.gap=gap;
            sf_audio.late += gap > (uint64_t)g_queue.capacity*400;
            sf_audio.empty += !g_queue.queued;
        }
        for(unsigned k=0;k<2*r->count;++k)
            sf_audio.clip += g_pcm[i][k]==32767 || g_pcm[i][k]==-32768;
        sf_audio.frames+=r->count;
        sf_audio.last=now;
        ++sf_audio.writes;
        if (!(sf_audio.writes%128))
            O2N_INFO("P316: PCM writes %u frames %lu elapsed_ms %lu empty %u late %u max_us %lu rail %u",
                sf_audio.writes,sf_audio.frames,(now-sf_audio.start)/19200,sf_audio.empty,sf_audio.late,sf_audio.gap*10/192,sf_audio.clip);
        g_queue.frames[i] = r->count;
        g_queue.queued += r->count;
    }
    r->free_frames = o2n_output_free(&g_queue);
    return 0;
}

/* One outstanding request, serialized by g_output_busy. Runtime-owned storage. */
static Thread sf_worker;
static bool sf_worker_ready;
static uint32_t sf_pending, sf_result;
static O2nOutputRequest *sf_req;
static void sf_audio_thread(void *arg)
{
    (void)arg;
    for (;;) {
        while (!__atomic_load_n(&sf_pending,__ATOMIC_ACQUIRE))
            svcWaitForAddress(&sf_pending,ArbitrationType_WaitIfEqual,0,-1);
        sf_result=o2n_output_service(sf_req);
        __atomic_store_n(&sf_pending,0,__ATOMIC_RELEASE);
        svcSignalToAddress(&sf_pending,SignalType_Signal,0,1);
    }
}
void sf_start_audio_worker(void)
{
    Result rc=threadCreate(&sf_worker,sf_audio_thread,NULL,NULL,0x8000,25,1);
    if (R_SUCCEEDED(rc)) {
        rc=threadStart(&sf_worker);
        if (R_FAILED(rc)) threadClose(&sf_worker);
    }
    sf_worker_ready=R_SUCCEEDED(rc);
    O2N_INFO("P316: dedicated audio worker core1 priority25 active %u rc %x",(unsigned)sf_worker_ready,rc);
}
bool sf_audio_submit(O2nOutputRequest *r,uint32_t *result)
{
    if (!sf_worker_ready) return false;
    sf_req=r;
    __atomic_store_n(&sf_pending,1,__ATOMIC_RELEASE);
    svcSignalToAddress(&sf_pending,SignalType_Signal,0,1);
    uint64_t deadline=armGetSystemTick()+96000000ull;
    while (__atomic_load_n(&sf_pending,__ATOMIC_ACQUIRE)) {
        uint64_t now=armGetSystemTick();
        if(now>=deadline) {
            *result=MAKERESULT(Module_Kernel,KernelError_TimedOut);
            return true;
        }
        svcWaitForAddress(&sf_pending,ArbitrationType_WaitIfEqual,1,(int64_t)((deadline-now)*10000/192));
    }
    *result=sf_result;
    return true;
}
