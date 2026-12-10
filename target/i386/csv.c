/*
 * QEMU CSV support
 *
 * Copyright: Hygon Info Technologies Ltd. 2022
 *
 * Author:
 *      Jiang Xin <jiangxin@hygon.cn>
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 */

#include "qemu/osdep.h"
#include "qemu/base64.h"
#include "qemu/error-report.h"
#include "qemu/memfd.h"
#include "qemu/range.h"
#include "qapi/error.h"
#include "sysemu/kvm.h"
#include "sysemu/runstate.h"
#include "exec/address-spaces.h"
#include "exec/ramblock.h"
#include "exec/memory.h"
#include "exec/ram_addr.h"
#include "migration/blocker.h"
#include "migration/qemu-file.h"
#include "migration/misc.h"
#include "migration/vmstate.h"
#include "monitor/monitor.h"
#include "hw/i386/x86.h"

#include <linux/kvm.h>
#include <linux/psp-sev.h>

#ifdef CONFIG_NUMA
#include <numaif.h>
#endif

#include "trace.h"
#include "cpu.h"
#include "sev.h"
#include "csv.h"

uint32_t csv3_pin_pages_count = 0;

#define CSV3_SMR_SIZE_FILE  "/sys/kernel/mm/csv3/smr_size"
static unsigned long *csv3_shared_bmap = NULL;
static unsigned int csv3_smr_size = 0;

bool csv_kvm_cpu_reset_inhibit;
uint32_t kvm_hygon_coco_ext;
uint32_t kvm_hygon_coco_ext_inuse;

static MemoryRegion *csv3_shared_memory;
static int csv3_shared_memfd = -1;

struct ConfidentialGuestMemoryEncryptionOps csv3_memory_encryption_ops = {
    .save_setup = sev_save_setup,
    .save_outgoing_page = NULL,
    .load_incoming_page = csv3_load_incoming_page,
    .is_gfn_in_unshared_region = sev_is_gfn_in_unshared_region,
    .save_outgoing_shared_regions_list = csv3_save_outgoing_shared_regions_list,
    .load_incoming_shared_regions_list = csv3_load_incoming_shared_regions_list,
    .queue_outgoing_page = csv3_queue_outgoing_page,
    .save_queued_outgoing_pages = csv3_save_queued_outgoing_pages,
    .queue_incoming_page = NULL,
    .load_queued_incoming_pages = NULL,
    .save_outgoing_cpu_state = csv3_save_outgoing_context,
    .load_incoming_cpu_state = csv3_load_incoming_context,
};

#define CSV3_OUTGOING_PAGE_NUM \
        (CSV3_OUTGOING_PAGE_WINDOW_SIZE / TARGET_PAGE_SIZE)
#define CSV3_OUTGOING_ADDR_LEN \
        (CSV3_OUTGOING_PAGE_NUM * sizeof(struct guest_addr_entry))

/*
 * The packet header and the migration context are small firmware blobs.
 * Cap the lengths read from the incoming stream, which is not trusted, so
 * that a corrupt or malicious stream cannot force an arbitrarily large
 * allocation.
 */
#define CSV3_MAX_PACKET_HDR_LEN     (64 * 1024)
#define CSV3_MAX_CONTEXT_LEN        (16 * 1024 * 1024)

Csv3GuestState csv3_guest = { 0 };

static Notifier csv3_migration_state;

static void csv3_migration_state_notifier(Notifier *notifier, void *data)
{
    MigrationState *s = data;

    if (migration_has_finished(s) ||
        migration_has_failed(s)) {
        /* if migration fails, reset secure_call_count_in_migration as zero */
        csv3_guest.secure_call_count_in_migration = 0;
        csv3_guest.migration_recv_start = 0;
    }
}

static unsigned int csv3_get_smr_size(void)
{
    FILE *fp;
    char buffer[64];
    unsigned int ret = 0;

    fp = fopen(CSV3_SMR_SIZE_FILE, "r");
    if (fp == NULL) {
        error_report("No csv3 smr size sysfs");
        goto exit;
    }

    if (NULL == fgets(buffer, sizeof(buffer), fp))
        goto exit;

    if (sscanf(buffer, "0x%x", &ret) == 1) {
        if (ret != 0 && (ret & (ret - 1)) == 0)
            goto exit;

        ret = 0;
    }

exit:
    if (fp)
        fclose(fp);

    return ret;
}

int
csv3_init(uint32_t policy, int fd, void *state, struct sev_ops *ops)
{
    MachineState *machine = MACHINE(qdev_get_machine());
    int fw_error;
    int ret;
    struct kvm_csv3_init_data data = { 0 };

#ifdef CONFIG_NUMA
    int mode;
    unsigned long nodemask;

    /* Set flags as 0 to retrieve the default NUMA policy. */
    ret = get_mempolicy(&mode, &nodemask, sizeof(nodemask) * 8, NULL, 0);
    if (ret == 0 && mode == MPOL_BIND)
        data.nodemask = nodemask;
#endif

    if (!ops || !ops->sev_ioctl || !ops->fw_error_to_str)
        return -1;

    csv3_guest.policy = policy;
    csv3_guest.secure_call_count = 0;
    if (csv3_enabled()) {
        /* bitmap_new() already returns a zeroed bitmap. */
        csv3_shared_bmap = bitmap_new(machine->ram_size >> TARGET_PAGE_BITS);

        ret = ops->sev_ioctl(fd, KVM_CSV3_INIT, &data, &fw_error);
        if (ret) {
            csv3_guest.policy = 0;
            g_free(csv3_shared_bmap);
            csv3_shared_bmap = NULL;
            error_report("%s: Fail to initialize ret=%d fw_error=%d '%s'",
                       __func__, ret, fw_error, ops->fw_error_to_str(fw_error));
            return -1;
        }

        kvm_csv3_allowed = true;

        csv3_guest.sev_fd = fd;
        csv3_guest.state = state;
        csv3_guest.sev_ioctl = ops->sev_ioctl;
        csv3_guest.fw_error_to_str = ops->fw_error_to_str;
        QTAILQ_INIT(&csv3_guest.dma_map_regions_list);
        qemu_mutex_init(&csv3_guest.dma_map_regions_list_mutex);
        csv3_guest.sev_send_start = ops->sev_send_start;
        csv3_guest.sev_receive_start = ops->sev_receive_start;
        csv3_guest.migration_recv_start = 0;

        csv3_smr_size = csv3_get_smr_size();
        migration_add_notifier(&csv3_migration_state, csv3_migration_state_notifier);
    }
    return 0;
}

bool
csv3_enabled(void)
{
    if (!is_hygon_cpu())
        return false;

    return sev_es_enabled() && (csv3_guest.policy & GUEST_POLICY_CSV3_BIT);
}

static bool
csv3_check_state(SevState state)
{
    return *((SevState *)csv3_guest.state) == state;
}

static int
csv3_ioctl(int cmd, void *data, int *error)
{
    if (csv3_guest.sev_ioctl)
        return csv3_guest.sev_ioctl(csv3_guest.sev_fd, cmd, data, error);
    else
        return -1;
}

/*
 * The firmware can transiently report -EBUSY while it is still busy with a
 * previous secure call.  Retry a bounded number of times, yielding the CPU
 * between attempts, so that a firmware that stays busy fails the operation
 * instead of spinning the migrating thread forever.
 */
#define CSV3_IOCTL_BUSY_RETRIES     100
#define CSV3_IOCTL_BUSY_DELAY_US    1000

static int
csv3_ioctl_retry_busy(int cmd, void *data, int *error)
{
    int ret, i;

    for (i = 0; i < CSV3_IOCTL_BUSY_RETRIES; i++) {
        ret = csv3_ioctl(cmd, data, error);
        if (ret != -EBUSY)
            return ret;
        g_usleep(CSV3_IOCTL_BUSY_DELAY_US);
    }

    error_report("CSV3 secure call 0x%x still busy after %d retries",
                 cmd, CSV3_IOCTL_BUSY_RETRIES);
    return ret;
}

static const char *
fw_error_to_str(int code)
{
    if (csv3_guest.fw_error_to_str)
        return csv3_guest.fw_error_to_str(code);
    else
        return NULL;
}

static int
csv3_launch_encrypt_data(uint64_t gpa, uint8_t *addr, uint64_t len)
{
    int ret, fw_error;
    struct kvm_csv3_launch_encrypt_data update;

    if (!addr || !len) {
        return 1;
    }

    update.gpa = (__u64)gpa;
    update.uaddr = (__u64)(unsigned long)addr;
    update.len = len;
    trace_kvm_csv3_launch_encrypt_data(gpa, addr, len);
    ret = csv3_ioctl(KVM_CSV3_LAUNCH_ENCRYPT_DATA, &update, &fw_error);
    if (ret) {
        error_report("%s: CSV3 LAUNCH_ENCRYPT_DATA ret=%d fw_error=%d '%s'",
                __func__, ret, fw_error, fw_error_to_str(fw_error));
    }

    return ret;
}

int
csv3_load_data(uint64_t gpa, uint8_t *ptr, uint64_t len, Error **errp)
{
    int ret = 0;

    if (!csv3_enabled()) {
        error_setg(errp, "%s: CSV3 is not enabled", __func__);
        return -1;
    }

    /* if CSV3 is in update state then load the data to secure memory */
    if (csv3_check_state(SEV_STATE_LAUNCH_UPDATE)) {
        ret = csv3_launch_encrypt_data(gpa, ptr, len);
        if (ret)
            error_setg(errp, "%s: CSV3 fail to encrypt data", __func__);
    }

    return ret;
}

int
csv3_launch_encrypt_vmcb(void)
{
    int ret, fw_error;

    if (!csv3_enabled()) {
        error_report("%s: CSV3 is not enabled", __func__);
        return -1;
    }

    ret = csv3_ioctl(KVM_CSV3_LAUNCH_ENCRYPT_VMCB, NULL, &fw_error);
    if (ret) {
        error_report("%s: CSV3 LAUNCH_ENCRYPT_VMCB ret=%d fw_error=%d '%s'",
                     __func__, ret, fw_error, fw_error_to_str(fw_error));
        goto err;
    }

err:
    return ret;
}

void
csv3_launch_finish_ex(char *host_data)
{
    int ret, fw_error;
    g_autofree guchar *blob = NULL;
    gsize len;
    struct kvm_csv3_launch_finish_ex *finish_ex = NULL;

    if (!host_data) {
        exit(1);
    }

    blob = qbase64_decode(host_data, -1, &len, NULL);

    if (!blob) {
        exit(1);
    }

    if (len != KVM_CSV3_HOST_DATA_SIZE) {
        error_report("%s: host_data length of %" G_GSIZE_FORMAT
                     " not equal to %d",
                     __func__, len, KVM_CSV3_HOST_DATA_SIZE);
        exit(1);
    }

    finish_ex = g_malloc0(sizeof(struct kvm_csv3_launch_finish_ex));
    memcpy(finish_ex->host_data, blob, len);

    trace_kvm_csv3_launch_finish_ex(host_data);
    ret = csv3_ioctl(KVM_CSV3_LAUNCH_FINISH_EX, finish_ex, &fw_error);
    if (ret) {
        error_report("%s: CSV3 LAUNCH_FINISH_EX ret=%d fw_error=%d '%s'",
                     __func__, ret, fw_error, fw_error_to_str(fw_error));
        exit(1);
    }

    g_free(finish_ex);
}

int csv3_shared_region_dma_map(uint64_t start, uint64_t end)
{
    MemoryRegionSection section;
    AddressSpace *as;
    QTAILQ_HEAD(, SharedRegionListener) *shared_region_listeners;
    SharedRegionListener *shl;
    MemoryListener *listener;
    uint64_t size;
    Csv3GuestState *s = &csv3_guest;
    struct dma_map_region *region, *pos;
    int ret = 0;

    if (!csv3_enabled())
        return 0;

    if (end <= start)
        return 0;

    shared_region_listeners = shared_region_listeners_get();
    if (QTAILQ_EMPTY(shared_region_listeners))
        return 0;

    size = end - start;

    qemu_mutex_lock(&s->dma_map_regions_list_mutex);
    QTAILQ_FOREACH(pos, &s->dma_map_regions_list, list) {
        if (start >= (pos->start + pos->size)) {
            continue;
        } else if ((start + size) <= pos->start) {
            break;
        } else {
            goto end;
        }
    }
    QTAILQ_FOREACH(shl, shared_region_listeners, next) {
        listener = shl->listener;
        as = shl->as;
        section = memory_region_find(as->root, start, size);
        if (!section.mr) {
            goto end;
        }

        if (!memory_region_is_ram(section.mr)) {
            memory_region_unref(section.mr);
            goto end;
        }

        if (listener->region_add) {
            listener->region_add(listener, &section);
        }
        memory_region_unref(section.mr);
    }

    region = g_malloc0(sizeof(*region));
    if (!region) {
        ret = -1;
        goto end;
    }
    region->start = start;
    region->size = size;

    if (pos) {
        QTAILQ_INSERT_BEFORE(pos, region, list);
    } else {
        QTAILQ_INSERT_TAIL(&s->dma_map_regions_list, region, list);
    }

end:
    qemu_mutex_unlock(&s->dma_map_regions_list_mutex);
    return ret;
}

void csv3_shared_region_release(uint64_t gpa, uint32_t num_pages)
{
    struct kvm_csv3_handle_memory mem = { 0 };
    uint64_t gpa_start = gpa;
    uint64_t gpa_end = gpa + ((uint64_t)num_pages << TARGET_PAGE_BITS);
    uint64_t length;
    RAMBlock *block = NULL;
    ram_addr_t offset;
    void *hva;
    int ret;

    if (!csv3_enabled() ||
        !(kvm_hygon_coco_ext_inuse & KVM_CAP_HYGON_COCO_EXT_CSV3_SP_MGR))
        return;

    if (!gpa || !num_pages)
        return;

    trace_kvm_csv3_shared_region_release(gpa, num_pages);

    while (gpa_start < gpa_end) {
        MemoryRegionSection mrs = memory_region_find(get_system_memory(),
                                                     gpa_start,
                                                     gpa_end - gpa_start);

        /* No valid MemoryRegion intersects the range [gpa_start, gpa_end). */
        if (!mrs.mr) {
            break;
        }

        gpa_start = (uint64_t)mrs.offset_within_address_space;
        length = int128_get64(mrs.size);

        /* Only handle guest ram. */
        if (!memory_region_is_ram(mrs.mr) ||
            memory_region_is_romd(mrs.mr) ||
            memory_region_is_rom(mrs.mr) ||
            !strcmp(memory_region_name(mrs.mr), "system.flash0") ||
            !strcmp(memory_region_name(mrs.mr), "system.flash1") ||
            !strcmp(memory_region_name(mrs.mr), "vga.vram")) {
            gpa_start += length;
            memory_region_unref(mrs.mr);
            continue;
        }

        hva = qemu_map_ram_ptr(mrs.mr->ram_block, mrs.offset_within_region);
        memory_region_unref(mrs.mr);

        block = qemu_ram_block_from_host(hva, false, &offset);

        /* When a CSV3 VM is using KVM_CAP_EXIT_CSV3_SECURE_CALL, we should
         * not attempt to unpin memory backed by 1G huge pages in the userspace
         * VMM.
         */
        if (block && kvm_csv3_npt_ex_enabled() &&
            qemu_ram_pagesize(block) == HUGE_PAGE_SIZE_1G) {
            gpa_start += length;
            continue;
        }

        if (!block || offset < ((uint64_t)hva & (block->mr->align - 1))) {
            gpa_start += 1 << TARGET_PAGE_BITS;
            continue;
        }

        if (length > (block->max_length - offset)) {
            length = block->max_length - offset;
        }

        mem.gpa = (__u64)gpa_start;
        mem.num_pages = (__u32)(length >> TARGET_PAGE_BITS);
        mem.opcode = (__u32)KVM_CSV3_RELEASE_SHARED_MEMORY;

        /* Return error only when KVM not support this ioctl. */
        ret = csv3_ioctl(KVM_CSV3_HANDLE_MEMORY, &mem, NULL);
        if (ret < 0) {
            error_report("%s: CSV3 unpin failed, ret %d", __func__, ret);
            return;
        }

        if (mem.handled0) {
            trace_kvm_csv3_unpinned(gpa_start, mem.start_hva, mem.unpinned);
            qatomic_sub(&csv3_pin_pages_count, mem.unpinned);
            gpa_start += (uint64_t)mem.handled0 << TARGET_PAGE_BITS;
        } else {
            gpa_start += 1 << TARGET_PAGE_BITS;
            continue;
        }

        ret = madvise((void *)mem.start_hva,
                      (uint64_t)mem.unpinned << TARGET_PAGE_BITS,
                      block->fd == -1 ? MADV_DONTNEED : MADV_REMOVE);
        /* madvise failure is not fatal. */
        if (ret) {
            error_report("%s: madvise [0x%llx, 0x%llx) failed:%d",
                         __func__, mem.start_hva,
                         mem.start_hva + ((uint64_t)mem.unpinned << TARGET_PAGE_BITS) - 1, ret);
        } else {
            trace_kvm_csv3_madvise_release(mem.start_hva, mem.unpinned);
        }
    }

    trace_kvm_csv3_pin_pages_count(qatomic_read(&csv3_pin_pages_count));
}

/*
 * Pin the guest pages starting at @gpa so that they stay resident in the
 * shared memory pool.  Return 0 on success, or a negative error code.
 * CSV3 being inactive, or KVM not providing the shared memory manager, is
 * not an error: there is nothing to pin.
 */
int csv3_shared_region_get(uint64_t gpa, uint32_t num_pages)
{
    struct kvm_csv3_handle_memory mem = { 0 };
    uint64_t gpa_start = gpa;
    uint64_t gpa_end = gpa + ((uint64_t)num_pages << TARGET_PAGE_BITS);
    uint64_t length;
    RAMBlock *block = NULL;
    ram_addr_t offset;
    void *hva;
    int ret;

    if (!csv3_enabled() ||
        !(kvm_hygon_coco_ext_inuse & KVM_CAP_HYGON_COCO_EXT_CSV3_SP_MGR))
        return 0;

    if (!gpa || !num_pages)
        return 0;

    trace_kvm_csv3_shared_region_get(gpa, num_pages);

    while (gpa_start < gpa_end) {
        MemoryRegionSection mrs = memory_region_find(get_system_memory(),
                                                     gpa_start,
                                                     gpa_end - gpa_start);

        /* No valid MemoryRegion intersects the range [gpa_start, gpa_end). */
        if (!mrs.mr) {
            break;
        }

        gpa_start = (uint64_t)mrs.offset_within_address_space;
        length = int128_get64(mrs.size);

        /* Only handle guest ram. */
        if (!memory_region_is_ram(mrs.mr) ||
            memory_region_is_romd(mrs.mr) ||
            memory_region_is_rom(mrs.mr) ||
            !strcmp(memory_region_name(mrs.mr), "system.flash0") ||
            !strcmp(memory_region_name(mrs.mr), "system.flash1") ||
            !strcmp(memory_region_name(mrs.mr), "vga.vram")) {
            gpa_start += length;
            memory_region_unref(mrs.mr);
            continue;
        }

        hva = qemu_map_ram_ptr(mrs.mr->ram_block, mrs.offset_within_region);
        memory_region_unref(mrs.mr);

        block = qemu_ram_block_from_host(hva, false, &offset);
        if (block)
            trace_kvm_csv3_shared_region_get_block(gpa_start, block->idstr);

        /* When a CSV3 VM is using KVM_CAP_EXIT_CSV3_SECURE_CALL, we should
         * not attempt to pin memory backed by 1G huge pages in the userspace
         * VMM.
         */
        if (block && kvm_csv3_npt_ex_enabled() &&
            qemu_ram_pagesize(block) == HUGE_PAGE_SIZE_1G) {
            gpa_start += length;
            continue;
        }

        if (!block || offset < ((uint64_t)hva & (block->mr->align - 1))) {
            gpa_start += 1 << TARGET_PAGE_BITS;
            continue;
        }

        if (length > (block->max_length - offset)) {
            length = block->max_length - offset;
        }

        mem.gpa = (__u64)gpa_start;
        mem.num_pages = (__u32)(length >> TARGET_PAGE_BITS);
        mem.opcode = (__u32)KVM_CSV3_GET_SHARED_MEMORY;

        ret = csv3_ioctl(KVM_CSV3_HANDLE_MEMORY, &mem, NULL);
        if (ret < 0) {
            error_report("%s: CSV3 pin failed, ret %d", __func__, ret);
            return ret;
        }

        if (mem.handled1) {
            trace_kvm_csv3_pinned(gpa_start, mem.pinned);
            qatomic_add(&csv3_pin_pages_count, mem.pinned);
            gpa_start += (uint64_t)mem.handled1 << TARGET_PAGE_BITS;
        } else {
            gpa_start += 1 << TARGET_PAGE_BITS;
        }
    }

    trace_kvm_csv3_pin_pages_count(qatomic_read(&csv3_pin_pages_count));

    return 0;
}

void csv3_shared_region_dma_unmap(uint64_t start, uint64_t end)
{
    MemoryRegionSection section;
    AddressSpace *as;
    QTAILQ_HEAD(, SharedRegionListener) *shared_region_listeners;
    SharedRegionListener *shl;
    MemoryListener *listener;
    uint64_t size;
    Csv3GuestState *s = &csv3_guest;
    struct dma_map_region *pos, *next_pos;

    if (!csv3_enabled())
        return;

    if (end <= start)
        return;

    shared_region_listeners = shared_region_listeners_get();
    if (QTAILQ_EMPTY(shared_region_listeners))
        return;

    size = end - start;

    qemu_mutex_lock(&s->dma_map_regions_list_mutex);
    QTAILQ_FOREACH_SAFE(pos, &s->dma_map_regions_list, list, next_pos) {
        uint64_t l, r;
        uint64_t curr_end = pos->start + pos->size;

        l = MAX(start, pos->start);
        r = MIN(start + size, pos->start + pos->size);
        if (l < r) {
            if ((start <= pos->start) && (start + size >= pos->start + pos->size)) {
                QTAILQ_FOREACH(shl, shared_region_listeners, next) {
                    listener = shl->listener;
                    as = shl->as;
                    section = memory_region_find(as->root, pos->start, pos->size);
                    if (!section.mr) {
                        goto end;
                    }
                    if (listener->region_del) {
                        listener->region_del(listener, &section);
                    }
                    memory_region_unref(section.mr);
                }

                QTAILQ_REMOVE(&s->dma_map_regions_list, pos, list);
                g_free(pos);
            }
        }
        if ((start + size) <= curr_end) {
            break;
        }
    }
end:
    qemu_mutex_unlock(&s->dma_map_regions_list_mutex);
    return;
}

void csv3_shared_memory_init(void)
{
    MachineState *machine = MACHINE(qdev_get_machine());
    X86MachineState *x86ms = X86_MACHINE(machine);
    MemoryRegion *csv3_ram_below_4g, *csv3_ram_above_4g;

    if (csv3_shared_memfd != -1)
        return;

    csv3_shared_memfd = qemu_memfd_create("csv3_shared_memfd",
                                          machine->ram_size,
                                          false,
                                          0,
                                          0,
                                          NULL);
    g_assert(csv3_shared_memfd != -1);

    csv3_ram_below_4g = g_malloc(sizeof(*csv3_ram_below_4g));
    csv3_ram_above_4g = g_malloc(sizeof(*csv3_ram_above_4g));

    csv3_shared_memory = g_malloc(sizeof(*csv3_shared_memory));

    memory_region_init_ram_from_fd(csv3_shared_memory,
                                   NULL,
                                   "csv3_shared_memory",
                                   machine->ram_size,
                                   RAM_SHARED | RAM_NORESERVE,
                                   csv3_shared_memfd,
                                   0,
                                   NULL);

    memory_region_set_unmergeable(csv3_shared_memory, 1);
    vmstate_register_ram_global(csv3_shared_memory);
    memory_region_init_alias(csv3_ram_below_4g, NULL, "csv3_ram_below-4g",
                             csv3_shared_memory, 0, x86ms->below_4g_mem_size);
    memory_region_add_subregion(address_space_csv3_shared_memory.root, 0,
                                csv3_ram_below_4g);
    memory_region_init_alias(csv3_ram_above_4g, NULL, "csv3_ram_above-4g",
                             csv3_shared_memory, x86ms->below_4g_mem_size,
                             x86ms->above_4g_mem_size);
    memory_region_add_subregion(address_space_csv3_shared_memory.root,
                                x86ms->above_4g_mem_start,
                                csv3_ram_above_4g);
}

/*
 * Translate a guest-supplied [gpa, gpa + size) range into an offset into
 * machine->ram, validating that the range is fully contained in guest RAM
 * and does not cross the PCI memory hole.
 *
 * Both gpa and size come from the guest, so the checks must not overflow:
 * compare size against the remaining region size instead of computing
 * gpa + size.  On failure, report the invalid range and return false.
 */
static bool csv3_gpa_to_ram_offset(const char *func, unsigned long gpa,
                                   unsigned long size, unsigned long *offset)
{
    MachineState *machine = MACHINE(qdev_get_machine());
    X86MachineState *x86ms = X86_MACHINE(machine);
    unsigned long ram_offset;

    if (gpa < x86ms->below_4g_mem_size) {
        /* The range must not cross into the memory hole. */
        if (size > x86ms->below_4g_mem_size - gpa)
            goto invalid;
        ram_offset = gpa;
    } else if (gpa >= x86ms->above_4g_mem_start) {
        ram_offset = gpa - x86ms->above_4g_mem_start;
        if (ram_offset > x86ms->above_4g_mem_size ||
            size > x86ms->above_4g_mem_size - ram_offset)
            goto invalid;
        ram_offset += x86ms->below_4g_mem_size;
    } else {
        /* The range starts inside the memory hole. */
        goto invalid;
    }

    /* machine->ram provides a contiguous view of guest RAM. */
    if (ram_offset > machine->ram_size ||
        size > machine->ram_size - ram_offset)
        goto invalid;

    if (offset)
        *offset = ram_offset;
    return true;

invalid:
    error_report("%s: invalid gpa 0x%lx size 0x%lx", func, gpa, size);
    return false;
}

/*
 * Install a shared-memory alias for an SMR-unaligned GPA range.
 *
 * For a GPA range that is NOT aligned to the CSV3 hardware SMR, the
 * guest's actual memory backend is csv3_shared_memfd (already mapped
 * into address_space_csv3_shared_memory by csv3_shared_memory_init()).
 *
 * Here we alias that csv3_shared_memfd-backed range into the system
 * address space at the same GPA with higher priority, so that guest
 * accesses to this GPA range hit the csv3_shared_memfd backend
 * instead of machine->ram.
 */
static void
csv3_process_smr_unaligned_shared_range(unsigned long gpa,
                                        unsigned long size)
{
    MemoryRegion *alias_mr;
    char *alias_name;
    unsigned long offset;

    /*
     * The range is guest-controlled; reject it instead of asserting.
     * The caller holds the BQL.
     */
    if (!csv3_gpa_to_ram_offset(__func__, gpa, size, &offset))
        return;

    alias_mr = g_new(MemoryRegion, 1);
    alias_name = g_strdup_printf("csv3_unalgn_alias_0x%lx", gpa);

    /*
     * Publish the bits atomically: the migration thread may read this
     * bitmap while the guest secure call is applied.
     */
    bitmap_set_atomic(csv3_shared_bmap, offset >> TARGET_PAGE_BITS,
                      size >> TARGET_PAGE_BITS);

    memory_region_init_alias(alias_mr, NULL, alias_name,
                             address_space_csv3_shared_memory.root,
                             gpa, size);
    memory_region_add_subregion_overlap(get_system_memory(), gpa, alias_mr, 1);

    g_free(alias_name);
}

/*
 * Split an SMR-unaligned shared GPA range into 2MB-aligned chunks
 * and install a csv3_shared_memfd alias for each chunk.
 *
 * After this function returns, every byte in [gpa, gpa + size) that
 * is not SMR-aligned is served by csv3_shared_memfd through the
 * aliases installed in the system address space.
 */
static void
csv3_sc_handle_smr_unaligned_shared_region(unsigned long gpa, unsigned long size)
{
    unsigned long head_size, hugepage_aligned_size, tail_size;
    unsigned long hugepage_size = HUGE_PAGE_SIZE_2M;

    head_size = QEMU_ALIGN_UP(gpa, hugepage_size) - gpa;
    if (head_size && size) {
        csv3_process_smr_unaligned_shared_range(gpa, MIN(head_size, size));
        if (head_size >= size)
            return;
    }

    hugepage_aligned_size = QEMU_ALIGN_DOWN(gpa + size, hugepage_size) -
                            QEMU_ALIGN_UP(gpa, hugepage_size);

    if (hugepage_aligned_size >= hugepage_size) {
        csv3_process_smr_unaligned_shared_range(
                                    QEMU_ALIGN_UP(gpa, hugepage_size),
                                    hugepage_aligned_size);
    }

    tail_size = (gpa + size) - QEMU_ALIGN_DOWN(gpa + size, hugepage_size);
    if (tail_size) {
        csv3_process_smr_unaligned_shared_range(
                                    QEMU_ALIGN_DOWN(gpa + size, hugepage_size),
                                    tail_size);
    }
}

/*
 * Expose an SMR-aligned shared GPA range in the CSV3 shared address
 * space.
 *
 * For a GPA range that is aligned to the CSV3 hardware SMR, the
 * guest's actual memory backend is machine->ram (i.e. the system
 * memory region).
 *
 * Here we alias that machine->ram-backed range into
 * address_space_csv3_shared_memory at the same GPA, so the shared
 * address space sees the SMR-aligned portion as shared while the
 * guest still accesses it through machine->ram in the system
 * address space. No alias is added to system_memory because
 * machine->ram already serves it there.
 */
static void
csv3_sc_handle_smr_aligned_shared_region(unsigned long gpa, unsigned long size)
{
    MemoryRegion *alias_mr;
    char *alias_name;

    /*
     * This range is also derived from guest-controlled input; validate it
     * so an invalid range cannot abort QEMU or install an out-of-bounds
     * alias.  The caller holds the BQL.
     */
    if (!csv3_gpa_to_ram_offset(__func__, gpa, size, NULL))
        return;

    alias_mr = g_new(MemoryRegion, 1);
    alias_name = g_strdup_printf("csv3_algn_alias_0x%lx", gpa);

    memory_region_init_alias(alias_mr, NULL, alias_name,
                             get_system_memory(), gpa, size);
    memory_region_set_unmergeable(alias_mr, 1);
    memory_region_add_subregion_overlap(address_space_csv3_shared_memory.root,
                                        gpa, alias_mr, 1);

    g_free(alias_name);
}

/*
 * Handle a guest secure call that converts a [gpa, gpa + size) range
 * from private to shared.
 *
 * Invariant:
 *   - If a GPA range is aligned to the CSV3 hardware SMR, the guest's
 *     actual memory backend for that range is machine->ram.
 *   - If a GPA range is NOT aligned to the CSV3 hardware SMR, the
 *     guest's actual memory backend for that range is
 *     csv3_shared_memfd.
 *
 * Accordingly the range is split into head (unaligned), middle
 * (SMR-aligned) and tail (unaligned) parts. The unaligned parts are
 * served from csv3_shared_memfd via aliases installed in
 * system_memory; the aligned part continues to be served from
 * machine->ram in system_memory, and is additionally aliased into
 * address_space_csv3_shared_memory so that the shared address space
 * tracks it as shared.
 */
static bool csv3_convert_private_to_shared(unsigned long gpa, unsigned long size,
                                           unsigned int smr_size, bool pin)
{
    unsigned long head_size, smr_aligned_size, tail_size;
    bool need_lock;

    if (!size || !smr_size || (smr_size & (smr_size - 1))) {
        error_report("%s: size or smr_size cannot be 0 or non-power-of-2",
                     __func__);
        return false;
    }

    if ((gpa & (TARGET_PAGE_SIZE - 1)) ||
        (size & (TARGET_PAGE_SIZE - 1))) {
        error_report("%s: gpa 0x%lx size 0x%lx are not page aligned",
                     __func__, gpa, size);
        return false;
    }

    if (!csv3_gpa_to_ram_offset(__func__, gpa, size, NULL))
        return false;

    /*
     * The aliases and the shared bitmap are updated under the BQL.  Take
     * it once for the whole conversion and publish secure_call_count
     * under the same lock, so that the snapshot taken by the migration
     * setup code (which also holds the BQL) never observes a conversion
     * that is only partially applied.  The incoming migration path
     * already holds the BQL.
     */
    need_lock = !csv3_guest.migration_recv_start;
    if (need_lock)
        bql_lock();

    trace_kvm_csv3_secure_call_dec(gpa, size, smr_size);

    /* SMR-unaligned shared memory lives within the csv3_root_shared_memory. */
    head_size = QEMU_ALIGN_UP(gpa, smr_size) - gpa;
    if (head_size) {
        csv3_sc_handle_smr_unaligned_shared_region(gpa, MIN(head_size, size));
        if (head_size >= size) {
            goto end;
        }
    }

    smr_aligned_size = QEMU_ALIGN_DOWN(gpa + size, smr_size)
                                - QEMU_ALIGN_UP(gpa, smr_size);
    if (smr_aligned_size)
        csv3_sc_handle_smr_aligned_shared_region(QEMU_ALIGN_UP(gpa, smr_size),
                                                 smr_aligned_size);

    tail_size = (gpa + size) - QEMU_ALIGN_DOWN(gpa + size, smr_size);
    if (tail_size)
        csv3_sc_handle_smr_unaligned_shared_region(
                    QEMU_ALIGN_DOWN(gpa + size, smr_size), tail_size);

end:
    qatomic_inc(&csv3_guest.secure_call_count);
    if (need_lock)
        bql_unlock();

    /*
     * On the source side the aliases are committed as soon as they are
     * installed, so the pin can be done right away.  During migration they
     * are still pending in the outer memory region transaction, so the
     * caller commits them first and pins in a separate pass.
     */
    if (pin &&
        csv3_shared_region_get(gpa, (size + TARGET_PAGE_SIZE - 1) >>
                                    TARGET_PAGE_BITS))
        return false;

    return true;
}

/*
 * The hardware has already applied the secure call when QEMU handles the
 * exit, so a conversion that QEMU cannot mirror must not be silently
 * dropped: the guest would keep running with a memory topology that
 * differs from the hardware view, and migration would treat the range as
 * private.  Stop the guest rather than continue in that state.
 */
static void csv3_secure_call_abort(void)
{
    error_report("CSV3 secure call cannot be applied consistently, "
                 "stopping the guest");
    vm_stop(RUN_STATE_PAUSED);
}

/*
 * Handle a guest secure call that converts a [gpa, gpa + size) range
 * from private to shared, pinning the resulting shared pages.
 */
void csv3_secure_call_convert_private_to_shared(unsigned long gpa, unsigned long size,
                                                unsigned int smr_size)
{
    if (!csv3_convert_private_to_shared(gpa, size, smr_size, true))
        csv3_secure_call_abort();
}

/*
 * Trim a CSV3 alias so that only its still-shared parts remain.
 *
 * A guest secure call may convert an arbitrary page-aligned subrange of
 * a previously shared alias back to private.  Removing the whole alias
 * would expose the private backend for pages that are still shared,
 * while keeping it would leave the shared backend mapped over pages
 * that are now private and would make is_csv3_shared_memory() disagree
 * with the actual mapping.  Split the alias at the converted range
 * boundaries instead.
 */
static void csv3_alias_split_at(MemoryRegion *parent, MemoryRegion *child,
                                MemoryRegion *alias_src,
                                const char *name_prefix,
                                bool unmergeable,
                                unsigned long gpa, unsigned long size)
{
    uint64_t start = child->addr;
    uint64_t end = start + int128_get64(child->size);
    uint64_t conv_end = gpa + size;
    MemoryRegion *alias_mr;
    char *alias_name;


    memory_region_del_subregion(parent, child);
    object_unparent(OBJECT(child));
    g_free(child);

    if (start < gpa) {
        alias_mr = g_new(MemoryRegion, 1);
        alias_name = g_strdup_printf("%s0x%lx", name_prefix, start);
        memory_region_init_alias(alias_mr, NULL, alias_name, alias_src,
                                 start, gpa - start);
        if (unmergeable)
            memory_region_set_unmergeable(alias_mr, 1);
        memory_region_add_subregion_overlap(parent, start, alias_mr, 1);
        g_free(alias_name);
    }

    if (conv_end < end) {
        alias_mr = g_new(MemoryRegion, 1);
        alias_name = g_strdup_printf("%s0x%lx", name_prefix, conv_end);
        memory_region_init_alias(alias_mr, NULL, alias_name, alias_src,
                                 conv_end, end - conv_end);
        if (unmergeable)
            memory_region_set_unmergeable(alias_mr, 1);
        memory_region_add_subregion_overlap(parent, conv_end, alias_mr, 1);
        g_free(alias_name);
    }
}

/*
 * Handle a guest secure call that converts a [gpa, gpa + size) range
 * from shared back to private.
 *
 * This is the inverse of csv3_secure_call_convert_private_to_shared():
 * it removes the per-call aliases that were installed in either
 * system_memory (for SMR-unaligned, csv3_shared_memfd-backed sub-
 * ranges) or address_space_csv3_shared_memory (for SMR-aligned,
 * machine->ram-backed sub-ranges), so the guest goes back to
 * accessing the private machine->ram backend through the system
 * address space alone.
 */
void csv3_secure_call_convert_shared_to_private(unsigned long gpa, unsigned long size,
                                                unsigned int smr_size)
{
    MemoryRegion *system = get_system_memory();
    MemoryRegion *shared = address_space_csv3_shared_memory.root;
    MemoryRegion *child, *next;
    bool need_lock;
    unsigned long offset;

    if (!size || !smr_size || (smr_size & (smr_size - 1))) {
        error_report("%s: size or smr_size cannot be 0 or non-power-of-2",
                     __func__);
        csv3_secure_call_abort();
        return;
    }

    if ((gpa & (TARGET_PAGE_SIZE - 1)) ||
        (size & (TARGET_PAGE_SIZE - 1))) {
        error_report("%s: gpa 0x%lx size 0x%lx are not page aligned",
                     __func__, gpa, size);
        csv3_secure_call_abort();
        return;
    }

    if (!csv3_gpa_to_ram_offset(__func__, gpa, size, &offset)) {
        csv3_secure_call_abort();
        return;
    }

    /* Unpin the SMR-unaligned unencrypted memory regions before
     * revoking the MemoryRegion overlay.
     */
    csv3_shared_region_release(gpa,
                    (size + TARGET_PAGE_SIZE - 1) >> TARGET_PAGE_BITS);
    trace_kvm_csv3_secure_call_enc(gpa, size, smr_size);

    /*
     * Take the BQL around the bitmap and alias updates, and
     * publish secure_call_count under the same lock once they
     * are complete, so a migration setup snapshot (taken with
     * the BQL held) cannot observe a partially applied
     * conversion.
     */
    need_lock = !csv3_guest.migration_recv_start;
    if (need_lock)
        bql_lock();

    /*
     * The secure call converted the whole [gpa, gpa + size) range back to
     * private, so clear its bitmap bits once here rather than once per
     * matching alias below.  Only the SMR-unaligned subranges were set in
     * the bitmap, so clearing the SMR-aligned part is a no-op.
     */
    bitmap_clear(csv3_shared_bmap, offset >> TARGET_PAGE_BITS,
                 size >> TARGET_PAGE_BITS);

    /*
     * Remove every alias previously installed by
     * csv3_process_smr_unaligned_shared_range() that falls within
     * [gpa, gpa + size). Match by the well-known name prefix to avoid
     * touching unrelated subregions (e.g. pc.ram, vga.vram) that may
     * happen to be covered by this GPA range.
     */
    QTAILQ_FOREACH_SAFE(child, &system->subregions, subregions_link, next) {
        uint64_t child_start, child_end;

        /* The subregions list is sorted by descending priority, so
         * once priority drops below CSV3 alias priority, no later CSV3
         * alias can match. The priority of target child must be 1, see
         * csv3_process_smr_unaligned_shared_range().
         */
        if (child->priority < 1)
            break;
        if (child->priority != 1 ||
            !child->name ||
            !g_str_has_prefix(child->name, "csv3_unalgn_alias_"))
            continue;

        child_start = child->addr;
        child_end = child_start + int128_get64(child->size);
        if (gpa < child_end && gpa + size > child_start)
            csv3_alias_split_at(system, child,
                                address_space_csv3_shared_memory.root,
                                "csv3_unalgn_alias_", false, gpa, size);
    }

    /*
     * Remove every alias previously installed by
     * csv3_sc_handle_smr_aligned_shared_region() in the CSV3 shared
     * address space within [gpa, gpa + size).
     */
    QTAILQ_FOREACH_SAFE(child, &shared->subregions, subregions_link, next) {
        uint64_t child_start, child_end;

        /* The subregions list is sorted by descending priority, so
         * once priority drops below CSV3 alias priority, no later CSV3
         * alias can match. The priority of target child must be 1, see
         * csv3_sc_handle_smr_aligned_shared_region().
         */
        if (child->priority < 1)
            break;
        if (child->priority != 1 ||
            !child->name ||
            !g_str_has_prefix(child->name, "csv3_algn_alias_"))
            continue;

        child_start = child->addr;
        child_end = child_start + int128_get64(child->size);
        if (gpa < child_end && gpa + size > child_start)
            csv3_alias_split_at(shared, child, get_system_memory(),
                                "csv3_algn_alias_", true, gpa, size);
    }

    qatomic_inc(&csv3_guest.secure_call_count);
    if (need_lock)
        bql_unlock();
}

bool is_csv3_shared_memory(unsigned long offset)
{
    MachineState *machine = MACHINE(qdev_get_machine());

    if (csv3_shared_bmap && offset < machine->ram_size)
        return test_bit(offset >> TARGET_PAGE_BITS, csv3_shared_bmap);
    else
        return false;
}

static inline hwaddr csv3_hva_to_gfn(uint8_t *ptr)
{
    ram_addr_t offset = RAM_ADDR_INVALID;

    kvm_physical_memory_addr_from_host(kvm_state, ptr, &offset);

    return offset >> TARGET_PAGE_BITS;
}

static int
csv3_send_start(QEMUFile *f, uint64_t *bytes_sent)
{
    if (!kvm_csv3_npt_ex_enabled())
        return -1;

    if (csv3_guest.sev_send_start)
        return csv3_guest.sev_send_start(f, bytes_sent);
    else
        return -1;
}

static int
csv3_send_get_packet_len(int *fw_err)
{
    int ret;
    struct kvm_csv3_send_encrypt_data update = {0};

    update.hdr_len = 0;
    update.trans_len = 0;
    ret = csv3_ioctl(KVM_CSV3_SEND_ENCRYPT_DATA, &update, fw_err);
    if (*fw_err != SEV_RET_INVALID_LEN) {
        error_report("%s: failed to get session length ret=%d fw_error=%d '%s'",
                    __func__, ret, *fw_err, fw_error_to_str(*fw_err));
        ret = 0;
        goto err;
    }

    if (update.hdr_len <= INT_MAX)
        ret = update.hdr_len;
    else
        ret = 0;

err:
    return ret;
}

/*
 * Return a transport buffer of at least @len bytes, reusing the one cached
 * for this migration direction.  The buffer is released by
 * csv3_send_finish() / csv3_receive_finish().  Use g_try_realloc() so that
 * a large allocation failure fails the migration instead of aborting.
 */
static guchar *
csv3_trans_buf_get(guchar **buf, size_t *buf_len, size_t len)
{
    guchar *new_buf;

    if (*buf_len >= len)
        return *buf;

    new_buf = g_try_realloc(*buf, len);
    if (!new_buf) {
        error_report("CSV3: cannot allocate the %zu-byte transport buffer",
                     len);
        return NULL;
    }

    *buf = new_buf;
    *buf_len = len;

    return new_buf;
}

static int
csv3_send_encrypt_data(Csv3GuestState *s, QEMUFile *f,
                       uint8_t *ptr, uint32_t size, uint64_t *bytes_sent)
{
    int ret, fw_error = 0;
    guchar *trans;
    size_t guest_addr_entry_num, trans_len;
    size_t i;
    struct kvm_csv3_send_encrypt_data update = { };

    /*
     * If this is first call then query the packet header bytes and allocate
     * the packet buffer.
     */
    if (!s->send_packet_hdr) {
        s->send_packet_hdr_len = csv3_send_get_packet_len(&fw_error);
        if (s->send_packet_hdr_len < 1) {
            error_report("%s: SEND_UPDATE fw_error=%d '%s'",
                         __func__, fw_error, fw_error_to_str(fw_error));
            return 1;
        }

        s->send_packet_hdr = g_new(gchar, s->send_packet_hdr_len);
    }

    if (!s->guest_addr_len || !s->guest_addr_data ||
        s->guest_addr_len % sizeof(struct guest_addr_entry) ||
        s->guest_addr_len > CSV3_OUTGOING_ADDR_LEN) {
        error_report("%s: invalid guest address buffer (len 0x%zx)",
                     __func__, s->guest_addr_len);
        return 1;
    }

    guest_addr_entry_num = s->guest_addr_len / sizeof(struct guest_addr_entry);
    trans_len = guest_addr_entry_num * TARGET_PAGE_SIZE;

    trans = csv3_trans_buf_get(&s->send_trans, &s->send_trans_len, trans_len);
    if (!trans)
        return 1;

    update.hdr_uaddr = (uintptr_t)s->send_packet_hdr;
    update.hdr_len = s->send_packet_hdr_len;
    update.guest_addr_data = (uintptr_t)s->guest_addr_data;
    update.guest_addr_len = s->guest_addr_len;
    update.trans_uaddr = (uintptr_t)trans;
    update.trans_len = trans_len;

    trace_kvm_csv3_send_encrypt_data(trans, update.trans_len);

    ret = csv3_ioctl_retry_busy(KVM_CSV3_SEND_ENCRYPT_DATA, &update,
                                &fw_error);

    if (ret) {
        error_report("%s: SEND_ENCRYPT_DATA ret=%d fw_error=%d '%s'",
                     __func__, ret, fw_error, fw_error_to_str(fw_error));
        goto err;
    }

    for (i = 0; i < guest_addr_entry_num; i++) {
        if (s->guest_addr_data[i].share)
            memcpy(trans + i * TARGET_PAGE_SIZE, (guchar *)s->guest_hva_data[i].hva,
                   TARGET_PAGE_SIZE);
    }

    qemu_put_be32(f, update.hdr_len);
    qemu_put_buffer(f, (uint8_t *)update.hdr_uaddr, update.hdr_len);
    *bytes_sent += 4 + update.hdr_len;

    qemu_put_be32(f, update.guest_addr_len);
    qemu_put_buffer(f, (uint8_t *)update.guest_addr_data, update.guest_addr_len);
    *bytes_sent += 4 + update.guest_addr_len;

    qemu_put_be32(f, update.trans_len);
    qemu_put_buffer(f, (uint8_t *)update.trans_uaddr, update.trans_len);
    *bytes_sent += (4 + update.trans_len);

err:
    s->guest_addr_len = 0;
    return ret;
}

int
csv3_queue_outgoing_page(uint8_t *ptr, uint32_t sz, uint64_t addr)
{
    Csv3GuestState *s = &csv3_guest;
    uint32_t i = 0;
    unsigned int count;

    count = qatomic_read(&s->secure_call_count);
    if (s->secure_call_count_in_migration != count) {
        error_report("Secure call happens during csv3 migration");
        goto err;
    }

    if (!s->guest_addr_data) {
        s->guest_hva_data = g_new0(struct guest_hva_entry, CSV3_OUTGOING_PAGE_NUM);
        s->guest_addr_data = g_new0(struct guest_addr_entry, CSV3_OUTGOING_PAGE_NUM);
        s->guest_addr_len = 0;
    }

    if (s->guest_addr_len >= sizeof(struct guest_addr_entry) * CSV3_OUTGOING_PAGE_NUM) {
        error_report("Failed to queue outgoing page");
        goto err;
    }

    i = s->guest_addr_len / sizeof(struct guest_addr_entry);
    s->guest_hva_data[i].hva = (uintptr_t)ptr;
    s->guest_addr_data[i].share = 0;
    s->guest_addr_data[i].reserved = 0;
    s->guest_addr_data[i].gfn = addr >> TARGET_PAGE_BITS;
    s->guest_addr_len += sizeof(struct guest_addr_entry);

    return 0;

err:
    s->secure_call_count_in_migration = 0;
    s->guest_addr_len = 0;

    if (s->guest_hva_data)
        g_free(s->guest_hva_data);

    if (s->guest_addr_data)
        g_free(s->guest_addr_data);

    s->guest_hva_data = 0;
    s->guest_addr_data = 0;

    return 1;
}

int
csv3_save_queued_outgoing_pages(QEMUFile *f, uint64_t *bytes_sent)
{
    Csv3GuestState *s = &csv3_guest;

    /*
     * If this is a first buffer then create outgoing encryption context
     * and write our PDH, policy and session data.
     */
    if (!csv3_check_state(SEV_STATE_SEND_UPDATE) &&
        csv3_send_start(f, bytes_sent)) {
        error_report("Failed to create outgoing context");
        return 1;
    }

    return csv3_send_encrypt_data(s, f, NULL, 0, bytes_sent);
}

static int
csv3_receive_start(QEMUFile *f)
{
    int ret;

    if (!kvm_csv3_npt_ex_enabled())
        return -1;

    if (csv3_guest.sev_receive_start) {
        ret = csv3_guest.sev_receive_start(f);
        if (ret)
            return ret;

        /*
         * csv3_load_shared_memory_region() runs on the migration thread,
         * which already holds the BQL: tell the conversion path not to
         * take it again.  The flag is cleared once the first data batch
         * has been applied (or when the incoming session is torn down),
         * so a vCPU that runs during postcopy locks as usual.
         */
        csv3_guest.migration_recv_start = 1;
        ret = csv3_load_shared_memory_region();
        if (ret)
            csv3_guest.migration_recv_start = 0;

        return ret;
    } else
        return -1;
}

static int csv3_receive_encrypt_data(QEMUFile *f, uint8_t *ptr)
{
    Csv3GuestState *s = &csv3_guest;
    int ret = 1, fw_error = 0;
    size_t i, guest_addr_entry_num, trans_len;
    gchar *hdr = NULL;
    guchar *trans = NULL;
    struct guest_addr_entry *guest_addr_data = NULL;
    struct kvm_csv3_receive_encrypt_data update = {};
    void *hva = NULL;
    MemoryRegion *mr = NULL;

    /* get packet header */
    update.hdr_len = qemu_get_be32(f);
    if (!update.hdr_len || update.hdr_len > CSV3_MAX_PACKET_HDR_LEN) {
        error_report("%s: invalid packet header length 0x%x",
                     __func__, update.hdr_len);
        goto err;
    }

    hdr = g_new(gchar, update.hdr_len);
    if (qemu_get_buffer(f, (uint8_t *)hdr, update.hdr_len) !=
        update.hdr_len) {
        error_report("%s: truncated packet header", __func__);
        goto err;
    }
    update.hdr_uaddr = (uintptr_t)hdr;

    /* get guest addr data */
    update.guest_addr_len = qemu_get_be32(f);

    if (update.guest_addr_len < sizeof(struct guest_addr_entry) ||
        update.guest_addr_len % sizeof(struct guest_addr_entry) ||
        update.guest_addr_len > CSV3_OUTGOING_ADDR_LEN) {
        error_report("%s: invalid guest address length 0x%x",
                     __func__, update.guest_addr_len);
        goto err;
    }

    guest_addr_data = (struct guest_addr_entry *)g_new(gchar, update.guest_addr_len);
    if (qemu_get_buffer(f, (uint8_t *)guest_addr_data,
                        update.guest_addr_len) != update.guest_addr_len) {
        error_report("%s: truncated guest address list", __func__);
        goto err;
    }
    update.guest_addr_data = (uintptr_t)guest_addr_data;

    guest_addr_entry_num = update.guest_addr_len / sizeof(struct guest_addr_entry);
    trans_len = guest_addr_entry_num * TARGET_PAGE_SIZE;

    /* get transport buffer */
    update.trans_len = qemu_get_be32(f);
    if (update.trans_len != trans_len) {
        error_report("%s: transport length 0x%x, expected 0x%zx",
                     __func__, update.trans_len, trans_len);
        goto err;
    }

    trans = csv3_trans_buf_get(&s->recv_trans, &s->recv_trans_len, trans_len);
    if (!trans)
        goto err;

    update.trans_uaddr = (uintptr_t)trans;
    if (qemu_get_buffer(f, (uint8_t *)update.trans_uaddr,
                        update.trans_len) != update.trans_len) {
        error_report("%s: truncated transport buffer", __func__);
        goto err;
    }

    /* update share memory. */
    for (i = 0; i < guest_addr_entry_num; i++) {
        uint64_t gfn;

        if (!guest_addr_data[i].share)
            continue;

        gfn = guest_addr_data[i].gfn;

        /*
         * The shared bit is produced by the source's firmware, but the
         * incoming stream is still untrusted: only pages covered by the
         * shared regions list received before RAM may be written, so a
         * corrupt stream cannot overwrite private guest memory.
         */
        if (sev_is_gfn_in_unshared_region(gfn)) {
            error_report("%s: shared page gfn 0x%" PRIx64
                         " is not in a shared region", __func__, gfn);
            goto err;
        }

        hva = gpa2hva(&mr, gfn << TARGET_PAGE_BITS, TARGET_PAGE_SIZE, NULL);
        if (!hva) {
            error_report("%s: cannot resolve shared page gfn 0x%" PRIx64,
                         __func__, gfn);
            goto err;
        }
        memcpy(hva, trans + i * TARGET_PAGE_SIZE, TARGET_PAGE_SIZE);

        /* Must be set zero as firmware defaults to using all-zero shared pages for HMAC. */
        memset(trans + i * TARGET_PAGE_SIZE, 0x00, TARGET_PAGE_SIZE);
    }

    trace_kvm_csv3_receive_encrypt_data(trans, update.trans_len, hdr, update.hdr_len);

    ret = csv3_ioctl_retry_busy(KVM_CSV3_RECEIVE_ENCRYPT_DATA, &update,
                                &fw_error);

    if (ret) {
        error_report("Error RECEIVE_ENCRYPT_DATA ret=%d fw_error=%d '%s'",
                     ret, fw_error, fw_error_to_str(fw_error));
        goto err;
    }

    csv3_guest.migration_recv_start = 0;

err:
    g_free(guest_addr_data);
    g_free(hdr);
    return ret;
}

int csv3_load_incoming_page(QEMUFile *f, uint8_t *ptr)
{
    /*
     * If this is first buffer and SEV is not in recieiving state then
     * use RECEIVE_START command to create a encryption context.
     */
    if (!csv3_check_state(SEV_STATE_RECEIVE_UPDATE) &&
        csv3_receive_start(f)) {
        return 1;
    }

    return csv3_receive_encrypt_data(f, ptr);
}

static int
csv3_send_get_context_len(int *fw_err, int *context_len, int *hdr_len)
{
    int ret = 0;
    struct kvm_csv3_send_encrypt_context update = { 0 };

    ret = csv3_ioctl(KVM_CSV3_SEND_ENCRYPT_CONTEXT, &update, fw_err);
    if (*fw_err != SEV_RET_INVALID_LEN) {
        error_report("%s: failed to get context length ret=%d fw_error=%d '%s'",
                    __func__, ret, *fw_err, fw_error_to_str(*fw_err));
        ret = -1;
        goto err;
    }

    if (update.trans_len <= INT_MAX && update.hdr_len <= INT_MAX) {
        *context_len = update.trans_len;
        *hdr_len = update.hdr_len;
    }
    ret = 0;
err:
    return ret;
}

static int
csv3_send_encrypt_context(Csv3GuestState *s, QEMUFile *f, uint64_t *bytes_sent)
{
    int ret, fw_error = 0;
    int context_len = 0;
    int hdr_len = 0;
    guchar *trans;
    guchar *hdr;
    struct kvm_csv3_send_encrypt_context update = { };
    unsigned int count;

    count = qatomic_read(&csv3_guest.secure_call_count);
    if (csv3_guest.secure_call_count_in_migration != count) {
        error_report("Secure call happens during csv3 migration");
        return -1;
    }

    ret = csv3_send_get_context_len(&fw_error, &context_len, &hdr_len);
    if (context_len < 1 || hdr_len < 1) {
        error_report("%s: fail to get context length fw_error=%d '%s'",
                     __func__, fw_error, fw_error_to_str(fw_error));
        return -1;
    }

    /* allocate transport buffer */
    trans = g_new(guchar, context_len);
    hdr = g_new(guchar, hdr_len);

    update.hdr_uaddr = (uintptr_t)hdr;
    update.hdr_len = hdr_len;
    update.trans_uaddr = (uintptr_t)trans;
    update.trans_len = context_len;

    trace_kvm_csv3_send_encrypt_context(trans, update.trans_len);

    ret = csv3_ioctl_retry_busy(KVM_CSV3_SEND_ENCRYPT_CONTEXT, &update,
                                &fw_error);

    if (ret) {
        error_report("%s: SEND_ENCRYPT_CONTEXT ret=%d fw_error=%d '%s'",
                     __func__, ret, fw_error, fw_error_to_str(fw_error));
        goto err;
    }

    qemu_put_be32(f, update.hdr_len);
    qemu_put_buffer(f, (uint8_t *)update.hdr_uaddr, update.hdr_len);
    *bytes_sent += 4 + update.hdr_len;

    qemu_put_be32(f, update.trans_len);
    qemu_put_buffer(f, (uint8_t *)update.trans_uaddr, update.trans_len);
    *bytes_sent += 4 + update.trans_len;

err:
    g_free(trans);
    g_free(hdr);
    return ret;
}

static int
csv3_receive_encrypt_context(Csv3GuestState *s, QEMUFile *f)
{
    int ret = 1, fw_error = 0;
    gchar *hdr = NULL, *trans = NULL;
    struct kvm_csv3_receive_encrypt_context update = {};

    /* get packet header */
    update.hdr_len = qemu_get_be32(f);
    if (!update.hdr_len || update.hdr_len > CSV3_MAX_PACKET_HDR_LEN) {
        error_report("%s: invalid packet header length 0x%x",
                     __func__, update.hdr_len);
        goto err;
    }

    hdr = g_new(gchar, update.hdr_len);
    if (qemu_get_buffer(f, (uint8_t *)hdr, update.hdr_len) !=
        update.hdr_len) {
        error_report("%s: truncated packet header", __func__);
        goto err;
    }
    update.hdr_uaddr = (uintptr_t)hdr;

    /* get transport buffer */
    update.trans_len = qemu_get_be32(f);
    if (!update.trans_len || update.trans_len > CSV3_MAX_CONTEXT_LEN) {
        error_report("%s: invalid context length 0x%x",
                     __func__, update.trans_len);
        goto err;
    }

    trans = g_new(gchar, update.trans_len);
    update.trans_uaddr = (uintptr_t)trans;
    if (qemu_get_buffer(f, (uint8_t *)update.trans_uaddr,
                        update.trans_len) != update.trans_len) {
        error_report("%s: truncated migration context", __func__);
        goto err;
    }

    trace_kvm_csv3_receive_encrypt_context(trans, update.trans_len, hdr, update.hdr_len);

    ret = csv3_ioctl_retry_busy(KVM_CSV3_RECEIVE_ENCRYPT_CONTEXT, &update,
                                &fw_error);

    if (ret) {
        error_report("Error RECEIVE_ENCRYPT_CONTEXT ret=%d fw_error=%d '%s'",
                     ret, fw_error, fw_error_to_str(fw_error));
        goto err;
    }

    /*
     * Mark the receiver's state like a source that has performed secure
     * calls.  The counter is local to this QEMU: it is snapshotted when
     * an outgoing migration starts and compared while pages are queued,
     * never sent on the stream, so marking it once here is enough.
     */
    qatomic_inc(&csv3_guest.secure_call_count);

err:
    g_free(trans);
    g_free(hdr);
    return ret;
}

int csv3_save_outgoing_context(QEMUFile *f, uint64_t *bytes_sent)
{
    Csv3GuestState *s = &csv3_guest;

    /* send csv3 context. */
    return csv3_send_encrypt_context(s, f, bytes_sent);
}

int csv3_load_incoming_context(QEMUFile *f)
{
    Csv3GuestState *s = &csv3_guest;

    /* receive csv3 context. */
    return csv3_receive_encrypt_context(s, f);
}

void csv3_send_finish(void)
{
    csv3_guest.secure_call_count_in_migration = 0;
    csv3_guest.guest_addr_len = 0;

    if (csv3_guest.guest_hva_data)
        g_free(csv3_guest.guest_hva_data);

    if (csv3_guest.guest_addr_data)
        g_free(csv3_guest.guest_addr_data);

    csv3_guest.guest_hva_data = 0;
    csv3_guest.guest_addr_data = 0;

    g_free(csv3_guest.send_trans);
    csv3_guest.send_trans = NULL;
    csv3_guest.send_trans_len = 0;
}

void csv3_receive_finish(void)
{
    csv3_guest.migration_recv_start = 0;

    g_free(csv3_guest.recv_trans);
    csv3_guest.recv_trans = NULL;
    csv3_guest.recv_trans_len = 0;
}

/*
 * Return true only if [addr, addr + size) has no guest RAM backing at
 * all, i.e. it is a pure MMIO/hole range for which the destination has
 * no shared aliases to re-establish.
 *
 * The range is guest-controlled and the list legitimately contains pure
 * MMIO entries (a TPM range, the PCI hole, ...).  Classify it against
 * the machine RAM layout instead of the first memory region returned by
 * memory_region_find(): the latter clips the section to the first
 * region it meets, so a range that starts in RAM and then crosses into
 * an MMIO hole (or the reverse) was misclassified as MMIO.  Such an
 * entry was then skipped, stayed in the shared region list, and later
 * let an incoming shared page pass the receive validation although no
 * shared backing had been installed for it.  Any range that does touch
 * RAM now either converts cleanly or fails the caller's range
 * validation.
 */
static bool is_gpa_mmio(uint64_t addr, uint64_t size)
{
    MachineState *machine = MACHINE(qdev_get_machine());
    X86MachineState *x86ms = X86_MACHINE(machine);
    uint64_t end, above_4g_end;

    if (!size)
        return false;

    end = addr + size;
    if (end < addr)
        end = UINT64_MAX;

    /* Intersects the below-4G RAM window? */
    if (addr < x86ms->below_4g_mem_size)
        return false;

    /* Intersects the above-4G RAM window? */
    above_4g_end = x86ms->above_4g_mem_start + x86ms->above_4g_mem_size;
    if (x86ms->above_4g_mem_size &&
        end > x86ms->above_4g_mem_start && addr < above_4g_end)
        return false;

    return true;
}

static int
csv3_shared_regions_handler(unsigned long gpa, unsigned long size,
                            long *param)
{
    unsigned long gpa_align;
    unsigned long gpa_align_end;

    if (size == 0 || param == NULL ||
        csv3_smr_size == 0 || ((csv3_smr_size - 1) & csv3_smr_size))
        return -1;

    /*
     * The guest can legitimately add non-RAM ranges such as shared
     * device MMIO pages to the list; they have no shared backing to
     * re-establish here.  Any other range that is not backed by RAM
     * means the source tracking is corrupt, so fail the migration
     * instead of silently skipping it.
     */
    if (is_gpa_mmio(gpa, size))
        return 0;

    if (!csv3_gpa_to_ram_offset(__func__, gpa, size, NULL))
        return -1;

    gpa_align = QEMU_ALIGN_UP(gpa, csv3_smr_size);
    gpa_align_end = QEMU_ALIGN_DOWN(gpa + size, csv3_smr_size);

    if (gpa_align_end > gpa_align)
        *param = (*param) + 1;

    /*
     * Several SMR-aligned shared regions can be alive at the same time --
     * the firmware's DXE decompression area and the kernel SWIOTLB bounce
     * buffer, for example -- and every one of them has to be re-established
     * on the incoming side.  The alias name is derived from the GPA, so one
     * call per region does not conflict.
     *
     * Only install the aliases here: they are still pending in the outer
     * memory region transaction opened by qemu_loadvm_state_main().  The
     * pages are pinned after that transaction is committed, see
     * csv3_shared_regions_pin_handler().
     */
    if (!csv3_convert_private_to_shared(gpa, size, csv3_smr_size, false))
        return -1;

    return 0;
}

static int
csv3_shared_regions_pin_handler(unsigned long gpa, unsigned long size,
                                long *param)
{
    (void)param;

    /* MMIO ranges in the list have no shared backing; skip them. */
    if (is_gpa_mmio(gpa, size))
        return 0;

    if (!csv3_gpa_to_ram_offset(__func__, gpa, size, NULL))
        return -1;

    /*
     * The aliases are committed now, so memory_region_find() and the KVM
     * memslots resolve [gpa, gpa + size) to csv3_shared_memfd instead of
     * pc.ram.  The GPAs stored in the list are page aligned.  Report a
     * pin failure so that the incoming migration fails instead of
     * completing with shared pages that were never pinned.
     */
    return csv3_shared_region_get(gpa, size >> TARGET_PAGE_BITS);
}

int csv3_load_shared_memory_region(void)
{
    int ret;
    int fw_error;
    long param;

    if (!csv3_enabled())
        return -1;

    if (!kvm_csv3_should_set_priv_mem()) {
        error_report("KVM_CAP_HYGON_COCO_EXT_CSV3_SET_PRIV_MEM is off");
        return -1;
    }

    trace_kvm_csv3_set_guest_private_memory();

    ret = csv3_ioctl(KVM_CSV3_SET_GUEST_PRIVATE_MEMORY, NULL, &fw_error);
    if (ret) {
        error_report("%s: CSV3 fail set private memory, ret = %d"
                     " fw_error=%d '%s'",
                     __func__, ret, fw_error, fw_error_to_str(fw_error));
        return -1;
    }

    param = 0;
    ret = sev_shared_regions_list_traversal(csv3_shared_regions_handler, &param);

    /*
     * qemu_loadvm_state_main() wraps the whole incoming load into a single
     * memory region transaction (see the memory region batching in
     * migration/savevm.c), so the aliases installed above stay pending until
     * that outer transaction is committed.  The page restore loop in
     * csv3_receive_encrypt_data() runs long before that and copies every
     * shared page to its guest address with gpa2hva(), which would resolve
     * through the stale private topology.  Force the aliases visible now;
     * memory_region_commit() only flushes the pending updates and leaves the
     * outer transaction open.
     */
    memory_region_commit();

    if (ret)
        return ret;

    /*
     * Pin in a second pass: while the aliases were being installed the GPAs
     * still resolved through the stale pc.ram topology, so pinning there
     * would have pinned the wrong pages.  memory_region_commit() has made
     * the csv3_shared_memfd aliases visible, so the shares now match the
     * memory the migration stream is about to write into.
     */
    return sev_shared_regions_list_traversal(csv3_shared_regions_pin_handler,
                                             &param);
}

int csv3_load_incoming_shared_regions_list(QEMUFile *f)
{
    int ret;
    unsigned int smr_size;
    unsigned int cpus, cores, threads, max_cpus;
    MachineState *machine = MACHINE(qdev_get_machine());

    smr_size = qemu_get_be32(f);
    if (smr_size == 0 || smr_size != csv3_smr_size) {
        error_report("invalid smr size %u, expected %u",
                     smr_size, csv3_smr_size);
        return -1;
    }

    cpus = qemu_get_be32(f);
    cores = qemu_get_be32(f);
    threads = qemu_get_be32(f);
    max_cpus = qemu_get_be32(f);

    if (cpus != machine->smp.cpus || cores != machine->smp.cores ||
        threads != machine->smp.threads || max_cpus != machine->smp.max_cpus) {
        error_report("invalid vcpu configure: cpus %u cores %u threads "
                     "%u max_cpus %u, expected cpus %u cores %u "
                     "threads %u max_cpus %u",
                     cpus, cores, threads, max_cpus,
                     machine->smp.cpus, machine->smp.cores,
                     machine->smp.threads, machine->smp.max_cpus);
        return -1;
    }

    ret = sev_load_incoming_shared_regions_list(f);
    if (ret) {
        error_report("failed to load shared regions list");
        return -1;
    }

    return 0;
}

int csv3_save_outgoing_shared_regions_list(QEMUFile *f, uint64_t *bytes_sent)
{
    unsigned int count;
    MachineState *machine = MACHINE(qdev_get_machine());

    /*
     * This runs from ram_save_setup() while
     * qemu_savevm_state_setup() holds the BQL, the same lock
     * under which the secure-call paths update the shared
     * bitmap and publish secure_call_count.  The snapshot
     * therefore never pairs a new count with a conversion that
     * is not fully applied yet.  The shared regions list itself
     * is copied under shared_regions_list_lock, because vCPU
     * threads mutate it from KVM_HC_MAP_GPA_RANGE without the
     * BQL.
     */
    assert(bql_locked());
    count = qatomic_read(&csv3_guest.secure_call_count);
    if (csv3_guest.secure_call_count_in_migration == 0)
        csv3_guest.secure_call_count_in_migration = count;

    if (csv3_smr_size == 0) {
        error_report("invalid csv3 smr size");
        return -1;
    }

    qemu_put_be32(f, csv3_smr_size);
    qemu_put_be32(f, machine->smp.cpus);
    qemu_put_be32(f, machine->smp.cores);
    qemu_put_be32(f, machine->smp.threads);
    qemu_put_be32(f, machine->smp.max_cpus);
    *bytes_sent += 20;

    return sev_save_outgoing_shared_regions_list(f, bytes_sent);
}

int csv3_set_guest_private_memory(Error **errp)
{
    int fw_error;
    int ret = 0;

    if (!csv3_enabled()) {
        error_setg(errp, "%s: CSV3 is not enabled", __func__);
        return -1;
    }

    /* if CSV3 is in update state then load the data to secure memory */
    if (csv3_check_state(SEV_STATE_LAUNCH_UPDATE)) {
        trace_kvm_csv3_set_guest_private_memory();
        ret = csv3_ioctl(KVM_CSV3_SET_GUEST_PRIVATE_MEMORY, NULL, &fw_error);
        if (ret)
            error_setg(errp, "%s: CSV3 fail set private memory, ret=%d"
                       " fw_error=%d '%s'",
                       __func__, ret, fw_error, fw_error_to_str(fw_error));
    }

    return ret;
}
