/*
 * triosim.c - triosim.h: rknpumcdm.sys's own files on triotest.c's NPU, kernel
 *             and VidMm, for the transport on the other side of the thunks
 *
 * Copyright (c) 2027 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#define TRIOTEST_LIB
#define SIM_PAGES   131072u
#include <sys/mman.h>
#include "triotest.c"
#include "triosim.h"

int (*sim_task)(const unsigned long long *words, unsigned n, void *(*at)(unsigned iova, size_t len), int core);

static struct prog *devs[64];
static int at_core;
static unsigned long wrong;

static void *sim_at(unsigned iova, size_t len)
{
    uint64_t pa = hw_walk(at_core, iova);
    size_t k;

    for (k = 4096; pa && k < (iova & 4095) + len; k += 4096)
        if (hw_walk(at_core, (iova & ~4095u) + (ULONG)k) != (pa & ~4095ull) + k)
            return NULL;
    return pa ? at_pa(pa) : NULL;
}

static void hw_compute(int n)
{
    unsigned char *p;

    at_core = n;
    p = sim_at(hw[n].base, hw[n].words * 8);
    if (!p || sim_task((const unsigned long long *)p, hw[n].words, sim_at, n))
        wrong++;
}

static void *pages_of(size_t n)
{
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);

    if (p == MAP_FAILED)
        die("no memory");
    return p;
}

/* it stays until the process ends, as a driver does */
void sim_on(void)
{
    if (ram)
        return;
    verbose = getenv("DRVTEST_VERBOSE") != NULL;
    now_case = "sim";
    ram = pages_of((size_t)PAGES * 4096);
    cache = pages_of((size_t)PAGES * 4096);
    clean = pages_of((size_t)PAGES * 4096);
    pthread_mutex_lock(&baton);
    if (!NT_SUCCESS(NpuMapNotifyStart()))
        die("the driver does not start");
    sim_start(0);
    /* TRIOSIM_NPUTRIO=0, TRIOSIM_NPUCHAIN=0: the registry's values, or a driver without them */
    ad->TrioOn = !(getenv("TRIOSIM_NPUTRIO") && !atoi(getenv("TRIOSIM_NPUTRIO")));
    ad->ChainOn = !(getenv("TRIOSIM_NPUCHAIN") && !atoi(getenv("TRIOSIM_NPUCHAIN")));
}

unsigned long long sim_ticks(void) { return (unsigned long long)++now; }
void sim_run(unsigned us) { run_us(us); }

unsigned sim_device(void)
{
    DXGKARG_CREATEDEVICE c;
    unsigned i;

    for (i = 1; i < ARRAYSIZE(devs) && devs[i]; i++)
        ;
    if (i == ARRAYSIZE(devs))
        die("too many devices");
    devs[i] = calloc(1, sizeof(*devs[i]));
    memset(&c, 0, sizeof(c));
    cur = &procs[0];
    if (!NT_SUCCESS(NmCreateDevice(ad, &c)))
        die("CreateDevice");
    devs[i]->dev = c.hDevice;
    return i;
}

void sim_device_end(unsigned dev)
{
    NmDestroyDevice(devs[dev]->dev);
    free(devs[dev]);
    devs[dev] = NULL;
}

static struct heap *heap_of(unsigned h)
{
    struct heap *x = heaps[h & 0xFF];

    if (!x || x->handle != h)
        die("a heap that is not there");
    return x;
}

unsigned sim_heap(unsigned dev, const void *priv, unsigned long long size)
{
    (void)size;
    return heap_make(devs[dev], *(const rknpu_mcdm_alloc *)priv)->handle;
}

void sim_heap_end(unsigned dev, unsigned heap)
{
    struct heap *h = heap_of(heap);

    if (!h->mapped)
        heap_op(h, DXGK_OPERATION_MAP_APERTURE_SEGMENT);
    heap_free(devs[dev], h);
}

void *sim_heap_cpu(unsigned heap) { return heap_cpu(heap_of(heap)); }

void sim_heaps_resident(const unsigned *h, unsigned n)
{
    unsigned i;

    for (i = 0; i < n; i++)
        if (!heap_of(h[i])->mapped)
            heap_op(heap_of(h[i]), DXGK_OPERATION_MAP_APERTURE_SEGMENT);
}

void sim_evict_all(void)
{
    unsigned i;

    vid_idle();
    for (i = 0; i < ARRAYSIZE(heaps); i++)
        if (heaps[i] && heaps[i]->mapped) {
            heap_op(heaps[i], DXGK_OPERATION_UNMAP_APERTURE_SEGMENT);
            hw_pages_go(pa_of(heaps[i]->pg), (uint64_t)heaps[i]->pages * 4096);
        }
}

unsigned sim_context(unsigned dev, unsigned node)
{
    (void)context(devs[dev], node);
    return dev * 4 + node;
}

void sim_context_end(unsigned ctx)
{
    vid_idle();
    NmDestroyContext(devs[ctx / 4]->cx[ctx % 4]);
    devs[ctx / 4]->cx[ctx % 4] = NULL;
}

int sim_render(unsigned ctx, const void *cmd, unsigned len, const unsigned *h, unsigned n)
{
    DXGK_ALLOCATIONLIST al[256];
    unsigned i;

    for (i = 0; i < n; i++)
        al[i].hDeviceSpecificAllocation = heap_of(h[i])->open;
    return render_cmd(devs[ctx / 4], ctx % 4, cmd, len, al, n);
}

unsigned sim_last_in(unsigned ctx) { return vid[ctx % 4].next; }
unsigned sim_last_done(unsigned ctx) { return vid[ctx % 4].done; }

int sim_escape(unsigned dev, void *buf, unsigned size)
{
    DXGKARG_ESCAPE e;

    cur = &procs[0];
    e.hDevice = dev ? devs[dev]->dev : NULL;
    e.pPrivateDriverData = buf;
    e.PrivateDriverDataSize = size;
    return NmEscape(ad, &e);
}

void sim_spoil(unsigned core, int how) { hw[core].next = how; }
unsigned long sim_starts(void) { return n_starts; }
unsigned long sim_chains(void) { return n_chains; }
unsigned long sim_wrong(void) { return wrong + n_badlink + n_dirty + n_unpaged + n_used + n_out + (unsigned long)bad; }
