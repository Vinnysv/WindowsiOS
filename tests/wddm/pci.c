// SPDX-License-Identifier: GPL-2.0-or-later
/* Drive the production PCIe controller and VirtIO GPU transport through the
   same ECAM and MMIO callbacks used by the guest. Only the IRQ sink, MMIO
   registration, and the consumer of the decoded aperture are simulated. */
#include "gpu3d.h"
#include "gpu_memory.h"
#include <stdio.h>
#include <stdlib.h>

static HvMachine machine;
static HvVirtio gpu, legacy;
static HvMmio *ecam, *low;
static unsigned checks, changes, irq_changes;
static uint64_t active;

#define CHECK(expr) do { ++checks; if (!(expr)) { \
    fprintf(stderr, "PCI check failed at %d: %s\n", __LINE__, #expr); exit(1); \
} } while (0)

int hv_machine_add_mmio(HvMachine *m, uint64_t pa, uint64_t size, void *opaque,
                        uint64_t (*read)(void *, uint64_t, unsigned),
                        void (*write)(void *, uint64_t, uint64_t, unsigned),
                        const char *name) {
    CHECK(m == &machine && m->nmmio < HV_MAX_MMIO);
    m->mmio[m->nmmio++] = (HvMmio){pa, size, opaque, read, write, name, 0};
    return 0;
}

void hv_dev_lock(HvMachine *m) { CHECK(m == &machine); }
void hv_dev_unlock(HvMachine *m) { CHECK(m == &machine); }

void hv_gpu_bar_update(HvMachine *m, uint64_t base, int enabled) {
    CHECK(m == &machine);
    CHECK(enabled ? base && !(base & (HV_GPU_WINDOW_BYTES - 1)) : !base);
    active = base;
    ++changes;
}

void hv_gicv3_set_irq(HvGic *g, int intid, int level) {
    (void)g;
    CHECK(intid == 32 + gpu.pci.slot);
    CHECK(level == (int)(!(irq_changes & 1)));
    ++irq_changes;
}
void hv_gicv3_pend(HvGic *g, int intid) { (void)g; (void)intid; abort(); }
void hv_gicv3_its_msi(HvGicIts *its, uint32_t id, uint32_t event) {
    (void)its; (void)id; (void)event; abort();
}

static uint64_t rd(HvVirtio *v, unsigned reg, unsigned bytes) {
    return ecam->read(ecam->opaque, ((uint64_t)v->pci.slot << 15) + reg, bytes);
}
static void wr(HvVirtio *v, unsigned reg, unsigned bytes, uint64_t data) {
    ecam->write(ecam->opaque, ((uint64_t)v->pci.slot << 15) + reg, data, bytes);
}

/* Follow the advertised chain like the Windows driver, without relying on
   a particular placement or ordering of the vendor capabilities. */
static unsigned inspect(HvVirtio *v, int expect_shm) {
    uint8_t occupied[256] = {0};
    unsigned types = 0, msix = 0, shm = 0;
    CHECK(rd(v, 0, 4) == 0x10501af4);
    CHECK(rd(v, 6, 2) & 0x10);
    for (unsigned i = rd(v, 0x34, 1); i; i = rd(v, i + 1, 1)) {
        CHECK(i >= 64 && i <= 244 && !(i & 3));
        unsigned id = rd(v, i, 1);
        unsigned len = id == 0x11 ? 12 : rd(v, i+2, 1);
        CHECK(len >= 12 && len <= 256-i);
        for (unsigned j = i; j < i+len; ++j) CHECK(!occupied[j]++);
        if (id == 0x11) {
            CHECK(!msix++);
            CHECK((rd(v,i+2,2) & 0x7ff) == 2);
            CHECK(rd(v,i+4,4) == 0 && rd(v,i+8,4) == 0x800);
            continue;
        }
        CHECK(id == 9);
        unsigned type = rd(v,i+3,1);
        CHECK(type == 8 || (type >= 1 && type <= 4));
        CHECK(!(types & (1u << type)));
        types |= 1u << type;
        if (type == 8) {
            shm = i;
            CHECK(len == 24 && rd(v,i+4,1) == 2 && rd(v,i+5,1) == 1);
            CHECK(rd(v,i+6,2) == 0 && rd(v,i+8,4) == 0 && rd(v,i+16,4) == 0);
            CHECK((rd(v,i+12,4) | (rd(v,i+20,4) << 32)) == HV_GPU_WINDOW_BYTES);
        } else {
            CHECK(rd(v,i+4,1) == 4);
            CHECK(len == (type == 2 ? 20 : 16));
            CHECK(rd(v,i+8,4) + rd(v,i+12,4) <= 0x4000);
            if (type == 2) CHECK(rd(v,i+16,4) == 4);
        }
    }
    CHECK(msix == 1 && types == (expect_shm ? 0x11e : 0x1e));
    return shm;
}

int main(void) {
    const uint64_t high = 0x8000000000ull, low_base = 0x10000000;
    const uint64_t step = HV_GPU_WINDOW_BYTES;
    HvPcie *p = hv_pcie_create(&machine,NULL,0x4010000000ull,1u<<28,low_base,0x2eff0000,32);
    CHECK(p && H3_BAR_SIZE == step && H3_BAR == 2);
    hv_pcie_add_high_mmio(p,high,high);
    ecam = &machine.mmio[0];
    low = &machine.mmio[1];
    hv_virtio_init(&legacy,&machine,16,0x038000,2,2);
    hv_virtio_enable_msix(&legacy);
    CHECK(hv_pcie_attach(p,&legacy.pci) == 1);
    CHECK(!inspect(&legacy,0));
    wr(&legacy,0x18,8,UINT64_MAX);
    CHECK(!rd(&legacy,0x18,8) && !changes);
    hv_virtio_init(&gpu,&machine,16,0x038000,2,0x1b);
    hv_virtio_enable_msix(&gpu);
    hv3_add_shm(&gpu);
    CHECK(hv_pcie_attach(p,&gpu.pci) == 2);
    hv3_add_shm(&gpu); /* idempotence */
    unsigned shm = inspect(&gpu,1);
    CHECK(shm != 0);
    for (unsigned i=0;i<24;i+=4) wr(&gpu,shm+i,4,UINT32_MAX);
    CHECK(inspect(&gpu,1) == shm);
    CHECK(!active);
    wr(&gpu,0x18,4,UINT32_MAX);
    wr(&gpu,0x1c,4,UINT32_MAX);
    CHECK(rd(&gpu,0x18,8) == (~(step-1) | 12));
    wr(&gpu,4,2,6);
    CHECK(!active);
    wr(&gpu,4,1,4);
    wr(&gpu,0x18,4,0x12345678);
    wr(&gpu,0x1c,4,high >> 32);
    CHECK(!active && rd(&gpu,0x18,4) == 12);
    wr(&gpu,4,1,6);
    CHECK(active == high);
    wr(&gpu,0x1b,1,0x7f);
    CHECK(active == high+step);
    wr(&gpu,0x18,8,2*high-step);
    CHECK(active == 2*high-step);
    wr(&gpu,0x18,8,2*high);
    CHECK(!active);
    wr(&gpu,0x18,8,0x40000000u);
    CHECK(!active);
    wr(&gpu,0x18,8,high);
    CHECK(active == high);
    /* Moving either this function's control BAR or another endpoint over
       the shared window must revoke decoding until the overlap is gone. */
    wr(&gpu,0x20,8,high+0x4000);
    CHECK(!active);
    wr(&gpu,0x20,8,low_base);
    CHECK(active == high);
    wr(&legacy,0x20,8,high+step-0x4000);
    CHECK(active == high);
    wr(&legacy,4,2,2);
    CHECK(!active);
    wr(&legacy,0x20,8,high+step);
    CHECK(active == high);
    wr(&legacy,0x20,8,high);
    CHECK(!active);
    wr(&legacy,4,2,0);
    CHECK(active == high);
    CHECK(low->read(low->opaque,0x04,4) == 0x1b);
    low->write(low->opaque,0x00,1,4);
    CHECK(low->read(low->opaque,0x04,4) == 1);
    hv_virtio_interrupt(&gpu);
    CHECK(low->read(low->opaque,0x1000,1) == 1 && irq_changes == 2);
    wr(&gpu,4,2,0);
    CHECK(!active);
    wr(&gpu,4,2,6);
    CHECK(active == high);
    hv_pcie_reset(p);
    CHECK(!active && !hv_pci_mem_enabled(&gpu.pci));
    CHECK(inspect(&gpu,1) == shm && !inspect(&legacy,0));
    free(p);
    printf("PCI GPU: %u checks, %u BAR updates, capabilities and reset passed\n",checks,changes);
    return 0;
}
