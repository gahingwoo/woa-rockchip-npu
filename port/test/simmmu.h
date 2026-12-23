/*
 * simmmu.h - a model of the NPU's IOMMU instances for the host tests
 *
 * Fake physical memory, page tables in it, and per instance the registers
 * drivers/rknpu/npudom.h and iommu.c program: DTE_ADDR, STATUS, COMMAND,
 * ZAP_ONE_LINE, and a TLB that keeps every line until it is zapped. A
 * translation walks the tables as the v2 format says. The model follows
 * rockchip-iommu.c and the driver's own use of the registers; whether the
 * RK3588 behaves so is the board's question. It counts register writes,
 * not time.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef SIMMMU_H
#define SIMMMU_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../../drivers/rknpu/npudom.h"

#define SIM_PAGE        4096u
#define SIM_INSTS       2u
#define SIM_TLB         256u

/* ---- fake physical memory: page number -> host page, 0 if nobody's ---- */

struct sim_mem {
	unsigned char **page;
	unsigned npages, next;
};

/* n contiguous pages over host memory p: the physical address. Never reused,
 * so a walk through freed memory finds nothing. */
static inline uint64_t sim_mem_add(struct sim_mem *m, void *p, unsigned n)
{
	unsigned first = m->next ? m->next : 16, i;

	if (first + n > m->npages) {
		unsigned want = (first + n) * 2;

		m->page = realloc(m->page, want * sizeof(*m->page));
		if (!m->page)
			abort();
		memset(m->page + m->npages, 0, (want - m->npages) * sizeof(*m->page));
		m->npages = want;
	}
	for (i = 0; i < n; i++)
		m->page[first + i] = (unsigned char *)p + (size_t)i * SIM_PAGE;
	m->next = first + n;
	return (uint64_t)first * SIM_PAGE;
}

static inline void sim_mem_drop(struct sim_mem *m, uint64_t pa, unsigned n)
{
	memset(m->page + pa / SIM_PAGE, 0, n * sizeof(*m->page));
}

static inline unsigned char *sim_mem_at(const struct sim_mem *m, uint64_t pa)
{
	uint64_t n = pa / SIM_PAGE;

	return n < m->npages && m->page[n] ? m->page[n] + pa % SIM_PAGE : NULL;
}

/* ---- a directory, filled as iommu.c fills one ---------------------------- */

struct sim_dom {
	uint32_t *dt, *pt[1024];
	uint64_t dt_pa, pt_pa[1024];
};

static inline uint32_t *sim_table(struct sim_mem *m, uint64_t *pa)
{
	uint32_t *t = calloc(1024, sizeof(*t));

	if (!t)
		abort();
	*pa = sim_mem_add(m, t, 1);
	return t;
}

static inline struct sim_dom *sim_dom_new(struct sim_mem *m)
{
	struct sim_dom *d = calloc(1, sizeof(*d));

	if (!d)
		abort();
	d->dt = sim_table(m, &d->dt_pa);
	return d;
}

static inline void sim_dom_free(struct sim_mem *m, struct sim_dom *d)
{
	unsigned i;

	for (i = 0; i < 1024; i++)
		if (d->pt[i]) {
			sim_mem_drop(m, d->pt_pa[i], 1);
			free(d->pt[i]);
		}
	sim_mem_drop(m, d->dt_pa, 1);
	free(d->dt);
	free(d);
}

/* n pages at iova: pa on, or gone again (writable < 0) */
static inline void sim_dom_map(struct sim_mem *m, struct sim_dom *d, uint32_t iova, uint64_t pa, unsigned n,
			       int writable)
{
	unsigned i;

	for (i = 0; i < n; i++, iova += SIM_PAGE, pa += SIM_PAGE) {
		unsigned di = iova >> 22;

		if (!d->pt[di]) {
			if (writable < 0)
				continue;
			d->pt[di] = sim_table(m, &d->pt_pa[di]);
			d->dt[di] = npud_dte(d->pt_pa[di]);
		}
		d->pt[di][iova >> 12 & 0x3FF] = writable < 0 ? 0 : npud_pte(pa, writable);
	}
}

/* ---- the instances of one core ------------------------------------------- */

struct sim_inst {
	uint32_t dte, status, fault_addr;
	struct { uint32_t vpn, pte; } tlb[SIM_TLB];     /* pte 0: empty */
};

struct sim_mmu {
	struct sim_mem *mem;
	unsigned ninst;
	struct sim_inst inst[SIM_INSTS];
	unsigned long long writes, reads;
	unsigned long long unstalled;   /* DTE_ADDR written with paging on and no stall */
	/* what a test breaks */
	int no_stall;                   /* ENABLE_STALL is never answered */
	int no_dte;                     /* DTE_ADDR does not take */
	int no_zap;                     /* ZAP_CACHE does nothing */
	unsigned pauses;
};

static inline unsigned int sim_mmu_rd(void *drv, unsigned int i, unsigned int reg)
{
	struct sim_mmu *u = drv;
	struct sim_inst *s = &u->inst[i];

	u->reads++;
	switch (reg) {
	case RK_MMU_DTE_ADDR:        return s->dte;
	case RK_MMU_STATUS:          return s->status;
	case RK_MMU_PAGE_FAULT_ADDR: return s->fault_addr;
	default:                     return 0;
	}
}

static inline void sim_mmu_wr(void *drv, unsigned int i, unsigned int reg, unsigned int v)
{
	struct sim_mmu *u = drv;
	struct sim_inst *s = &u->inst[i];
	unsigned t;

	u->writes++;
	if (reg == RK_MMU_DTE_ADDR) {
		if ((s->status & RK_MMU_STATUS_PAGING) && !(s->status & RK_MMU_ST_STALL_ACTIVE))
			u->unstalled++;
		if (!u->no_dte)
			s->dte = v;
	} else if (reg == RK_MMU_ZAP_ONE_LINE) {
		for (t = 0; t < SIM_TLB; t++)
			if (s->tlb[t].vpn == v >> 12)
				s->tlb[t].pte = 0;
	} else if (reg == RK_MMU_COMMAND) {
		switch (v) {
		case RK_MMU_CMD_ENABLE_PAGING:  s->status |= RK_MMU_STATUS_PAGING; break;
		case RK_MMU_CMD_DISABLE_PAGING: s->status &= ~RK_MMU_STATUS_PAGING; break;
		case RK_MMU_CMD_ENABLE_STALL:
			if ((s->status & RK_MMU_STATUS_PAGING) && !(s->status & RK_MMU_ST_PAGE_FAULT_ACTIVE) &&
			    !u->no_stall)
				s->status |= RK_MMU_ST_STALL_ACTIVE;
			break;
		case RK_MMU_CMD_DISABLE_STALL:  s->status &= ~RK_MMU_ST_STALL_ACTIVE; break;
		case RK_MMU_CMD_PAGE_FAULT_DONE: s->status &= ~RK_MMU_ST_PAGE_FAULT_ACTIVE; break;
		case RK_MMU_CMD_ZAP_CACHE:
			if (!u->no_zap)
				memset(s->tlb, 0, sizeof(s->tlb));
			break;
		case RK_MMU_CMD_FORCE_RESET:
			memset(s, 0, sizeof(*s));
			break;
		default: break;
		}
	}
}

static inline void sim_mmu_pause(void *drv)
{
	((struct sim_mmu *)drv)->pauses++;
}

static inline npud_ops sim_mmu_ops(struct sim_mmu *u)
{
	npud_ops o;

	o.drv = u;
	o.rd = sim_mmu_rd;
	o.wr = sim_mmu_wr;
	o.pause = sim_mmu_pause;
	return o;
}

/* iommu.c MmuEnable's outcome: reset, directory, empty TLB, paging on */
static inline void sim_mmu_enable(struct sim_mmu *u, uint32_t dte)
{
	unsigned i;

	for (i = 0; i < u->ninst; i++) {
		sim_mmu_wr(u, i, RK_MMU_COMMAND, RK_MMU_CMD_FORCE_RESET);
		sim_mmu_wr(u, i, RK_MMU_DTE_ADDR, dte);
		sim_mmu_wr(u, i, RK_MMU_COMMAND, RK_MMU_CMD_ZAP_CACHE);
		sim_mmu_wr(u, i, RK_MMU_COMMAND, RK_MMU_CMD_ENABLE_PAGING);
	}
}

/*
 * One access of the core through instance i: the host byte behind iova (good
 * to the end of its page), or NULL after a page fault, which leaves the
 * instance as the hardware does. With paging off the address is physical.
 */
static inline unsigned char *sim_mmu_at(struct sim_mmu *u, unsigned i, uint32_t iova, int write)
{
	struct sim_inst *s = &u->inst[i];
	uint32_t vpn = iova >> 12, pte, need = NPUD_PTE_VALID | (write ? NPUD_PTE_WRITE : NPUD_PTE_READ);
	unsigned t = (vpn * 2654435761u) >> 24;

	if (!(s->status & RK_MMU_STATUS_PAGING))
		return sim_mem_at(u->mem, iova);
	if (s->tlb[t].pte && s->tlb[t].vpn == vpn) {
		pte = s->tlb[t].pte;
	} else {
		const uint32_t *dt = (const uint32_t *)sim_mem_at(u->mem, npud_entry_pa(s->dte)), *pt = NULL;

		if (dt && (dt[iova >> 22] & NPUD_PTE_VALID))
			pt = (const uint32_t *)sim_mem_at(u->mem, npud_entry_pa(dt[iova >> 22]));
		pte = pt ? pt[vpn & 0x3FF] : 0;
		if (pte & NPUD_PTE_VALID) {
			s->tlb[t].vpn = vpn;
			s->tlb[t].pte = pte;
		}
	}
	if ((pte & need) != need) {
		s->status |= RK_MMU_ST_PAGE_FAULT_ACTIVE;
		s->fault_addr = iova;
		return NULL;
	}
	return sim_mem_at(u->mem, npud_entry_pa(pte) + (iova & 0xFFF));
}

/* len bytes at iova to or from host; 0, or -1 at the first page that faults */
static inline int sim_mmu_copy(struct sim_mmu *u, unsigned i, uint32_t iova, void *host, size_t len, int write)
{
	unsigned char *h = host;

	while (len) {
		size_t n = SIM_PAGE - iova % SIM_PAGE;
		unsigned char *p = sim_mmu_at(u, i, iova, write);

		if (!p)
			return -1;
		if (n > len)
			n = len;
		if (write)
			memcpy(p, h, n);
		else
			memcpy(h, p, n);
		iova += (uint32_t)n;
		h += n;
		len -= n;
	}
	return 0;
}

#endif /* SIMMMU_H */
