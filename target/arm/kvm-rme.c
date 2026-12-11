/*
 * QEMU Arm RME support
 *
 * Copyright Linaro 2024
 */

#include "qemu/osdep.h"

#include "hw/arm/virt.h"
#include "hw/arm/smmuv3.h"
#include "hw/boards.h"
#include "hw/core/cpu.h"
#include "hw/loader.h"
#include "hw/qdev-core.h"
#include "hw/pci/pci.h"
#include "hw/tpm/tpm_log.h"
#include "kvm_arm.h"
#include "migration/blocker.h"
#include "qapi/error.h"
#include "qemu/base64.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "qom/object_interfaces.h"
#include "exec/confidential-guest-support.h"
#include "sysemu/kvm.h"
#include "sysemu/runstate.h"
#include "hw/vfio/pci.h"
#ifdef CONFIG_CCA_UB
#include "hw/ub/hisi/ubc.h"
#include "hw/ub/ub.h"
#include "hw/vfio/ub.h"
#endif

#define TYPE_RME_GUEST "rme-guest"
OBJECT_DECLARE_SIMPLE_TYPE(RmeGuest, RME_GUEST)

#define UB_EID_MARKER          0x8000
#define UB_EID_MASK            0x7fff

#define RME_PAGE_SIZE qemu_real_host_page_size()

#define RME_MEASUREMENT_LOG_SIZE    (64 * KiB)

#define RME_MAX_CFG		3

typedef struct RmeLogFiletype {
    uint32_t event_type;
    /* Description copied into the log event */
    const char *desc;
} RmeLogFiletype;

typedef struct {
    hwaddr base;
    hwaddr size;
    uint8_t *blob_ptr;
    RmeLogFiletype *filetype;
} RmeRamRegion;

struct RmeGuest {
    ConfidentialGuestSupport parent_obj;
    Notifier rom_load_notifier;
    GSList *ram_regions;

    char *personalization_value_str;
    uint8_t personalization_value[ARM_RME_CONFIG_RPV_SIZE];
    RmeGuestMeasurementAlgorithm measurement_algo;
    bool use_measurement_log;
    bool hisi_cca_enable;

    RmeRamRegion init_ram;
    uint8_t ipa_bits;
    size_t num_cpus;

    TpmLog *log;
    GHashTable *images;
};

OBJECT_DEFINE_SIMPLE_TYPE_WITH_INTERFACES(RmeGuest, rme_guest, RME_GUEST,
                                          CONFIDENTIAL_GUEST_SUPPORT,
                                          { TYPE_USER_CREATABLE }, { })

typedef struct {
    char        signature[16];
    char        name[32];
    char        version[40];
    uint64_t    ram_size;
    uint32_t    num_cpus;
    uint64_t    flags;
} EventLogVmmVersion;

typedef struct {
    uint32_t    id;
    uint32_t    data_size;
    uint8_t     data[];
} EventLogTagged;

#define EVENT_LOG_TAG_REALM_CREATE  1
#define EVENT_LOG_TAG_INIT_RIPAS    2
#define EVENT_LOG_TAG_REC_CREATE    3

#define REALM_PARAMS_FLAG_SVE       (1 << 1)
#define REALM_PARAMS_FLAG_PMU       (1 << 2)

#define REC_CREATE_FLAG_RUNNABLE    (1 << 0)

static RmeGuest *rme_guest;

bool kvm_arm_rme_enabled(void)
{
    return !!rme_guest;
}

hwaddr rme_mask_share_bit(hwaddr addr)
{
    const hwaddr address_mask = MAKE_64BIT_MASK(0, rme_guest->ipa_bits - 1);
    return addr & address_mask;
}

static int rme_init_measurement_log(MachineState *ms)
{
    Object *log;
    gpointer filename;
    TpmLogDigestAlgo algo;
    RmeLogFiletype *filetype;

    if (!rme_guest->use_measurement_log) {
        return 0;
    }

    switch (rme_guest->measurement_algo) {
    case RME_GUEST_MEASUREMENT_ALGORITHM_SHA256:
        algo = TPM_LOG_DIGEST_ALGO_SHA256;
        break;
    case RME_GUEST_MEASUREMENT_ALGORITHM_SHA512:
        algo = TPM_LOG_DIGEST_ALGO_SHA512;
        break;
    default:
        g_assert_not_reached();
    }

    log = object_new_with_props(TYPE_TPM_LOG, OBJECT(rme_guest),
                                "log", &error_fatal,
                                "digest-algo", TpmLogDigestAlgo_str(algo),
                                NULL);

    tpm_log_create(TPM_LOG(log), RME_MEASUREMENT_LOG_SIZE, &error_fatal);
    rme_guest->log = TPM_LOG(log);

    /*
     * Write down the image names we're expecting to encounter when handling the
     * ROM load notifications, so we can record the type of image being loaded
     * to help the verifier.
     */
    rme_guest->images = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                              g_free);

    filename = g_strdup(ms->kernel_filename);
    if (filename) {
        filetype = g_new0(RmeLogFiletype, 1);
        filetype->event_type = TCG_EV_POST_CODE2;
        filetype->desc = "KERNEL";
        g_hash_table_insert(rme_guest->images, filename, (gpointer)filetype);
    }

    filename = g_strdup(ms->initrd_filename);
    if (filename) {
        filetype = g_new0(RmeLogFiletype, 1);
        filetype->event_type = TCG_EV_POST_CODE2;
        filetype->desc = "INITRD";
        g_hash_table_insert(rme_guest->images, filename, (gpointer)filetype);
    }

    filename = g_strdup(ms->firmware);
    if (filename) {
        filetype = g_new0(RmeLogFiletype, 1);
        filetype->event_type = TCG_EV_EFI_PLATFORM_FIRMWARE_BLOB2;
        filetype->desc = "FIRMWARE";
        g_hash_table_insert(rme_guest->images, filename, filetype);
    }

    filename = g_strdup(ms->dtb);
    if (!filename) {
        filename = g_strdup("dtb");
    }
    filetype = g_new0(RmeLogFiletype, 1);
    filetype->event_type = TCG_EV_POST_CODE2;
    filetype->desc = "DTB";
    g_hash_table_insert(rme_guest->images, filename, filetype);

    return 0;
}

static int rme_log_event_tag(uint32_t id, uint8_t *data, size_t size,
                             Error **errp)
{
    int ret;
    EventLogTagged event = {
        .id = id,
        .data_size = size,
    };
    GByteArray *bytes = g_byte_array_new();

    if (!rme_guest->log) {
        return 0;
    }

    g_byte_array_append(bytes, (uint8_t *)&event, sizeof(event));
    g_byte_array_append(bytes, data, size);
    ret = tpm_log_add_event(rme_guest->log, TCG_EV_EVENT_TAG, bytes->data,
                             bytes->len, NULL, 0, errp);
    g_byte_array_free(bytes, true);
    return ret;
}

/* Log VM type and Realm Descriptor create */
static int rme_log_realm_create(Error **errp)
{
    int ret;
    ARMCPU *cpu;
    EventLogVmmVersion vmm_version = {
        .signature = "VM VERSION",
        .name = "QEMU",
        .version = QEMU_VERSION,
        .ram_size = cpu_to_le64(rme_guest->init_ram.size),
        .num_cpus = cpu_to_le32(rme_guest->num_cpus),
        .flags = 0,
    };
    struct {
        uint64_t    flags;
        uint8_t     s2sz;
        uint8_t     sve_vl;
        uint8_t     num_bps;
        uint8_t     num_wps;
        uint8_t     pmu_num_ctrs;
        uint8_t     hash_algo;
    } params = {
        .s2sz = rme_guest->ipa_bits,
    };

    if (!rme_guest->log) {
        return 0;
    }

    ret = tpm_log_add_event(rme_guest->log, TCG_EV_NO_ACTION,
                            (uint8_t *)&vmm_version, sizeof(vmm_version),
                            NULL, 0, errp);
    if (ret) {
        return ret;
    }

    /* With KVM all CPUs have the same capability */
    cpu = ARM_CPU(first_cpu);
    if (cpu->has_pmu) {
        params.flags |= REALM_PARAMS_FLAG_PMU;
        params.pmu_num_ctrs = FIELD_EX64(cpu->isar.reset_pmcr_el0, PMCR, N);
    }

    if (cpu->sve_max_vq) {
        params.flags |= REALM_PARAMS_FLAG_SVE;
        params.sve_vl = cpu->sve_max_vq - 1;
    }

    params.num_bps = FIELD_EX64_IDREG(&cpu->isar, ID_AA64DFR0, BRPS);
    params.num_wps = FIELD_EX64_IDREG(&cpu->isar, ID_AA64DFR0, WRPS);

    switch (rme_guest->measurement_algo) {
    case RME_GUEST_MEASUREMENT_ALGORITHM_SHA256:
        params.hash_algo = ARM_RME_CONFIG_MEASUREMENT_ALGO_SHA256;
        break;
    case RME_GUEST_MEASUREMENT_ALGORITHM_SHA512:
        params.hash_algo = ARM_RME_CONFIG_MEASUREMENT_ALGO_SHA512;
        break;
    default:
        g_assert_not_reached();
    }

    return rme_log_event_tag(EVENT_LOG_TAG_REALM_CREATE, (uint8_t *)&params,
                             sizeof(params), errp);
}

/* unmeasured images are logged with @data == NULL */
static int rme_log_image(RmeLogFiletype *filetype, uint8_t *data, hwaddr base,
                          size_t size, Error **errp)
{
    int ret;
    size_t desc_size;
    GByteArray *event = g_byte_array_new();
    struct UefiPlatformFirmwareBlob2Head head = {0};
    struct UefiPlatformFirmwareBlob2Tail tail = {0};

    if (!rme_guest->log) {
        return 0;
    }

    if (!filetype) {
        error_setg(errp, "cannot log image without a filetype");
        return -1;
    }

    /* EV_POST_CODE2 strings are not NUL-terminated */
    desc_size = strlen(filetype->desc);
    head.blob_description_size = desc_size;
    tail.blob_base = cpu_to_le64(base);
    tail.blob_size = cpu_to_le64(size);

    g_byte_array_append(event, (guint8 *)&head, sizeof(head));
    g_byte_array_append(event, (guint8 *)filetype->desc, desc_size);
    g_byte_array_append(event, (guint8 *)&tail, sizeof(tail));

    ret = tpm_log_add_event(rme_guest->log, filetype->event_type, event->data,
                            event->len, data, size, errp);
    g_byte_array_free(event, true);
    return ret;
}

static int rme_log_ripas(hwaddr base, size_t size, Error **errp)
{
    struct {
        uint64_t base;
        uint64_t size;
    } init_ripas = {
        .base = cpu_to_le64(base),
        .size = cpu_to_le64(size),
    };

    return rme_log_event_tag(EVENT_LOG_TAG_INIT_RIPAS, (uint8_t *)&init_ripas,
                             sizeof(init_ripas), errp);
}

static int rme_log_rec(uint64_t flags, uint64_t pc, uint64_t gprs[8], Error **errp)
{
    struct {
        uint64_t flags;
        uint64_t pc;
        uint64_t gprs[8];
    } rec_create = {
        .flags = cpu_to_le64(flags),
        .pc = cpu_to_le64(pc),
        .gprs[0] = cpu_to_le64(gprs[0]),
        .gprs[1] = cpu_to_le64(gprs[1]),
        .gprs[2] = cpu_to_le64(gprs[2]),
        .gprs[3] = cpu_to_le64(gprs[3]),
        .gprs[4] = cpu_to_le64(gprs[4]),
        .gprs[5] = cpu_to_le64(gprs[5]),
        .gprs[6] = cpu_to_le64(gprs[6]),
        .gprs[7] = cpu_to_le64(gprs[7]),
    };

    return rme_log_event_tag(EVENT_LOG_TAG_REC_CREATE, (uint8_t *)&rec_create,
                             sizeof(rec_create), errp);
}

static int rme_populate_range(hwaddr base, size_t size, bool measure,
                              Error **errp);

static int rme_close_measurement_log(Error **errp)
{
    int ret;
    hwaddr base;
    size_t size;
    RmeLogFiletype filetype = {
        .event_type = TCG_EV_POST_CODE2,
        .desc = "LOG",
    };

    if (!rme_guest->log) {
        return 0;
    }

    base = object_property_get_uint(OBJECT(rme_guest->log), "load-addr", errp);
    if (*errp) {
        return -1;
    }

    size = object_property_get_uint(OBJECT(rme_guest->log), "max-size", errp);
    if (*errp) {
        return -1;
    }

    /* Log the log itself */
    ret = rme_log_image(&filetype, NULL, base, size, errp);
    if (ret) {
        return ret;
    }

    ret = tpm_log_write_and_close(rme_guest->log, errp);
    if (ret) {
        return ret;
    }

    ret = rme_populate_range(base, size, /* measure */ false, errp);
    if (ret) {
        return ret;
    }

    g_hash_table_destroy(rme_guest->images);

    /* The log is now in the guest. Free this object */
    object_unparent(OBJECT(rme_guest->log));
    rme_guest->log = NULL;
    return 0;
}

static int rme_configure_one(RmeGuest *guest, uint32_t cfg, Error **errp)
{
    int ret;
    const char *cfg_str;
    struct arm_rme_config args = {
        .cfg = cfg,
    };

    switch (cfg) {
    case ARM_RME_CONFIG_RPV:
        memcpy(args.rpv, guest->personalization_value, ARM_RME_CONFIG_RPV_SIZE);
        cfg_str = "personalization value";
        break;
    case ARM_RME_CONFIG_HASH_ALGO:
        switch (guest->measurement_algo) {
        case RME_GUEST_MEASUREMENT_ALGORITHM_SHA256:
            args.hash_algo = ARM_RME_CONFIG_MEASUREMENT_ALGO_SHA256;
            break;
        case RME_GUEST_MEASUREMENT_ALGORITHM_SHA512:
            args.hash_algo = ARM_RME_CONFIG_MEASUREMENT_ALGO_SHA512;
            break;
        default:
            g_assert_not_reached();
        }
        cfg_str = "hash algorithm";
        break;
    case ARM_RME_CONFIG_HISI_CCA:
        /* By default HISI_CCA is off, there is no need to call hisi_cca_enable=0 */
        if (!guest->hisi_cca_enable)
            return 0;
        args.hisi_cca_enable = (__u8)guest->hisi_cca_enable;
        cfg_str = "hisi cca enabled";
        break;
    case ARM_RME_CONFIG_VSMMU_IRQS: {
        VirtMachineState *vms = VIRT_MACHINE(qdev_get_machine());

        if (!virt_has_smmuv3(vms)) {
            return 0;
        }
        args.vsmmu_irqs.event_spi = vms->irqmap[VIRT_SMMU] + SMMU_IRQ_EVTQ;
        args.vsmmu_irqs.gerror_spi = vms->irqmap[VIRT_SMMU] + SMMU_IRQ_GERROR;
        cfg_str = "vsmmu irqs";
        break;
    }
#ifdef CONFIG_CCA_UB
    case ARM_RME_CONFIG_UMMU_IRQS: {
        VirtMachineState *vms = VIRT_MACHINE(qdev_get_machine());

        if (!vms->ummu) {
            return 0;
        }
        args.ummu_irqs.event_spi = vms->irqmap[VIRT_SMMU] + NUM_SMMU_IRQS;
        args.ummu_irqs.gerror_spi = vms->irqmap[VIRT_SMMU] + NUM_SMMU_IRQS + 1;
        cfg_str = "ummu irqs";
        break;
    }
#endif
    default:
        g_assert_not_reached();
    }

    ret = kvm_vm_enable_cap(kvm_state, KVM_CAP_ARM_RME, 0,
                            KVM_CAP_ARM_RME_CONFIG_REALM, (intptr_t)&args);
    if (ret) {
        error_setg_errno(errp, -ret, "failed to configure %s", cfg_str);
    }
    return ret;
}

static int rme_configure(Error **errp)
{
    int ret;
    size_t option;
    const uint32_t config_options[] = {
        ARM_RME_CONFIG_RPV,
        ARM_RME_CONFIG_HASH_ALGO,
        ARM_RME_CONFIG_HISI_CCA,
        ARM_RME_CONFIG_VSMMU_IRQS,
#ifdef CONFIG_CCA_UB
        ARM_RME_CONFIG_UMMU_IRQS,
#endif
    };

    for (option = 0; option < ARRAY_SIZE(config_options); option++) {
        ret = rme_configure_one(rme_guest, config_options[option], errp);
        if (ret) {
            return ret;
        }
    }
    return 0;
}

static int rme_init_ram(RmeRamRegion *ram, Error **errp)
{
    int ret;
    hwaddr start = QEMU_ALIGN_DOWN(ram->base, RME_PAGE_SIZE);
    hwaddr end = QEMU_ALIGN_UP(ram->base + ram->size, RME_PAGE_SIZE);
    struct arm_rme_init_ripas init_args = {
        .base = start,
        .size = end - start,
    };

    ret = kvm_vm_enable_cap(kvm_state, KVM_CAP_ARM_RME, 0,
                            KVM_CAP_ARM_RME_INIT_RIPAS_REALM,
                            (intptr_t)&init_args);
    if (ret) {
        error_setg_errno(errp, -ret,
                         "failed to init RAM [0x%"HWADDR_PRIx", 0x%"HWADDR_PRIx")",
                         start, end);
        return ret;
    }

    return rme_log_ripas(ram->base, ram->size, errp);
}

static int rme_populate_range(hwaddr base, size_t size, bool measure,
                              Error **errp)
{
    int ret;
    hwaddr start = QEMU_ALIGN_DOWN(base, RME_PAGE_SIZE);
    hwaddr end = QEMU_ALIGN_UP(base + size, RME_PAGE_SIZE);
    struct arm_rme_populate_realm populate_args = {
        .base = start,
        .size = end - start,
        .flags = measure ? KVM_ARM_RME_POPULATE_FLAGS_MEASURE : 0,
    };

    ret = kvm_vm_enable_cap(kvm_state, KVM_CAP_ARM_RME, 0,
                            KVM_CAP_ARM_RME_POPULATE_REALM,
                            (intptr_t)&populate_args);
    if (ret) {
        error_setg_errno(errp, -ret,
                   "failed to populate realm [0x%"HWADDR_PRIx", 0x%"HWADDR_PRIx")",
                   start, end);
    }
    return ret;
}

static void rme_populate_ram_region(gpointer data, gpointer err)
{
    Error **errp = err;
    const RmeRamRegion *region = data;

    if (*errp) {
        return;
    }

    rme_populate_range(region->base, region->size, /* measure */ true, errp);
    if (*errp) {
        return;
    }

    rme_log_image(region->filetype, region->blob_ptr, region->base,
                  region->size, errp);
}

static int rme_init_cpus(Error **errp)
{
    int ret;
    CPUState *cs;
    bool logged_primary_cpu = false;

    CPU_FOREACH(cs) {
        ARMCPU *cpu = ARM_CPU(cs);
        Error *local_err = NULL;

        /*
         * Realm vCPUs are not resettable (kvm_arch_cpu_check_are_resettable()
         * returns false), so qemu_system_reset() skips
         * cpu_synchronize_all_post_reset(). do_cpu_reset() sets the boot
         * entry state (PC/x0 for direct kernel boot) in QEMU only; push it
         * to KVM here so that KVM_ARM_VCPU_FINALIZE picks up the correct
         * entry point instead of the reset-time zeroed registers. Registers
         * are still settable by the VMM at this point.
         */
        ret = kvm_arch_put_registers(cs, KVM_PUT_FULL_STATE, &local_err);
        if (ret) {
            error_propagate_prepend(errp, local_err,
                                    "RME: failed to sync boot registers: ");
            return ret;
        }

        ret = kvm_arm_vcpu_finalize(cs, KVM_ARM_VCPU_REC);
        if (ret) {
            error_setg_errno(errp, -ret, "failed to finalize vCPU");
            return ret;
        }

        if (!logged_primary_cpu) {
            ret = rme_log_rec(REC_CREATE_FLAG_RUNNABLE, cpu->env.pc,
                              cpu->env.xregs, errp);
            if (ret) {
                return ret;
            }

            logged_primary_cpu = true;
        }
    }
    return 0;
}

static void rme_map_ram_realm(hwaddr base, uint64_t size)
{
    int ret;

    struct kvm_cap_arm_rme_map_ram_args init_args = {
        .ram_base = base,
        .ram_size = size,
    };

    ret = kvm_vm_enable_cap(kvm_state, KVM_CAP_ARM_RME, 0, KVM_CAP_ARM_RME_MAP_RAM_HISI_CCA,
                            (intptr_t)&init_args);
    if (ret) {
        error_report("RME: failed to map ram range (0x%"HWADDR_PRIx", 0x%"HWADDR_PRIx"): %s",
                     base, size, strerror(-ret));
        exit(1);
    }
}

static void rme_map_ram(hwaddr base, size_t size, GSList *ram_regions)
{
    uint64_t last_end = base;
    GSList *current = ram_regions;

    while (current != NULL) {
        RmeRamRegion *region = (RmeRamRegion*)current->data;
        if (region->base >= base + size) {
            break;
        }
        if (base >= region->base + region->size) {
            current = current->next;
            continue;
        }

        if (region->base > last_end) {
            rme_map_ram_realm(last_end, region->base - last_end);
        }

        last_end = region->base + region->size;
        current = current->next;
    }

    if (base + size > last_end) {
        rme_map_ram_realm(last_end, base + size - last_end);
    }
}

#ifdef CONFIG_CCA_UB
static int rme_init_vummu(Error **errp)
{
    VirtMachineState *vms = VIRT_MACHINE(qdev_get_machine());
    struct kvm_arm_vummu_init args = {0};
    int ret;

    if (!vms->ummu) {
        return 0;
    }

    args.ipa_base = vms->memmap[VIRT_UBC_BASE_REG].base + UMMU_REG_OFFSET;
    args.ipa_size = SINGLE_UMMU_REG_SIZE;

    ret = kvm_vm_ioctl(kvm_state, KVM_ARM_VUMMU_INIT, &args);
    if (ret) {
        if (ret == -ENOTTY) {
            warn_report("KVM_ARM_VUMMU_INIT not supported by host kernel; "
                        "the realm UMMU window is unbacked (realm VMs use the "
                        "external vUMMU only — UB passthrough will not work)");
            return 0;
        }
        error_setg_errno(errp, -ret,
                         "KVM_ARM_VUMMU_INIT failed for ipa=0x%llx size=0x%llx",
                         (unsigned long long)args.ipa_base,
                         (unsigned long long)args.ipa_size);
        return -1;
    }

    info_report("vUMMU bound at realm IPA [0x%llx..0x%llx)",
                (unsigned long long)args.ipa_base,
                (unsigned long long)(args.ipa_base + args.ipa_size));
    return 0;
}
#endif

static int rme_create_realm(Error **errp)
{
    int ret;

    if (rme_configure(errp)) {
        return -1;
    }

    ret = kvm_vm_enable_cap(kvm_state, KVM_CAP_ARM_RME, 0,
                            KVM_CAP_ARM_RME_CREATE_REALM);
    if (ret) {
        error_setg_errno(errp, -ret, "failed to create Realm Descriptor");
        return -1;
    }

    if (rme_log_realm_create(errp)) {
        return -1;
    }

#ifdef CONFIG_CCA_UB
    if (rme_init_vummu(errp)) {
        return -1;
    }
#endif

    if (rme_init_ram(&rme_guest->init_ram, errp)) {
        return -1;
    }

    g_slist_foreach(rme_guest->ram_regions, rme_populate_ram_region, errp);

    // rust-rmm：enable DA
    MachineState *ms = MACHINE(qdev_get_machine());
    if (ms->iommu || rme_guest->hisi_cca_enable) {
        rme_map_ram(rme_guest->init_ram.base, rme_guest->init_ram.size, rme_guest->ram_regions);
    }

    g_slist_free_full(g_steal_pointer(&rme_guest->ram_regions), g_free);
    if (*errp) {
        return -1;
    }

    if (rme_init_cpus(errp)) {
        return -1;
    }

    if (rme_close_measurement_log(errp)) {
        return -1;
    }

    ret = kvm_vm_enable_cap(kvm_state, KVM_CAP_ARM_RME, 0,
                            KVM_CAP_ARM_RME_ACTIVATE_REALM);
    if (ret) {
        error_setg_errno(errp, -ret, "failed to activate realm");
        return -1;
    }

    kvm_mark_guest_state_protected();
    return 0;
}

static void rme_vm_state_change(void *opaque, bool running, RunState state)
{
    Error *err = NULL;

    if (!running) {
        return;
    }

    if (rme_create_realm(&err)) {
        error_propagate_prepend(&error_fatal, err, "RME: ");
    }
}

static char *rme_get_rpv(Object *obj, Error **errp)
{
    RmeGuest *guest = RME_GUEST(obj);

    return g_strdup(guest->personalization_value_str);
}

static void rme_set_rpv(Object *obj, const char *value, Error **errp)
{
    RmeGuest *guest = RME_GUEST(obj);
    g_autofree uint8_t *rpv = NULL;
    size_t len;

    rpv = qbase64_decode(value, -1, &len, errp);
    if (!rpv) {
        return;
    }

    if (len != sizeof(guest->personalization_value)) {
        error_setg(errp,
                   "expecting a Realm Personalization Value of size %zu, got %zu\n",
                   sizeof(guest->personalization_value), len);
        return;
    }
    memcpy(guest->personalization_value, rpv, len);

    /* Save the value so we don't need to encode it in the getter */
    g_free(guest->personalization_value_str);
    guest->personalization_value_str = g_strdup(value);
}

#ifdef CONFIG_CCA_UB
int rme_ub_iova_to_ipa(uint64_t eid, uint64_t tid, uint64_t iova, uint64_t *ipa)
{
    struct arm_rme_ub_iova_to_ipa trans_args = {
        .eid = eid,
        .tid = tid,
        .iova = iova,
    };
    int ret;

    ret = kvm_vm_enable_cap(kvm_state, KVM_CAP_ARM_RME, 0,
                            KVM_CAP_ARM_RME_UB_IOVA_TO_IPA,
                            (intptr_t)&trans_args);
    if (ret) {
        return ret;
    }

    *ipa = trans_args.ipa;
    return 0;
}

int rme_fixup_usi_route(struct kvm_irq_routing_entry *route, uint64_t address,
                        UBDevice *dev)
{
    uint64_t phys_eid = 0;
    uint64_t ipa = 0;
    uint32_t guest_eid;
    uint32_t tid;
    int ret;

    if (!object_dynamic_cast(OBJECT(dev), TYPE_VFIO_UB)) {
        return 0;
    }

    guest_eid = ub_dev_get_guest_eid(dev);
    tid = ub_dev_get_token_id(dev);

    if (guest_eid > UB_EID_MASK) {
        return 1;
    }

    if (get_vfio_ub_dev_eid_wide(guest_eid, &phys_eid) == false) {
        return 1;
    }

    ret = rme_ub_iova_to_ipa(phys_eid, tid, address, &ipa);
    if (ret) {
        return 1;
    }

    route->u.msi.address_lo = (uint32_t)ipa;
    route->u.msi.address_hi = ipa >> 32;

    return 0;
}
#endif /* CONFIG_CCA_UB */

static int rme_get_measurement_algo(Object *obj, Error **errp)
{
    RmeGuest *guest = RME_GUEST(obj);

    return guest->measurement_algo;
}

static void rme_set_measurement_algo(Object *obj, int algo, Error **errp)
{
    RmeGuest *guest = RME_GUEST(obj);

    guest->measurement_algo = algo;
}

static bool rme_get_measurement_log(Object *obj, Error **errp)
{
    RmeGuest *guest = RME_GUEST(obj);

    return guest->use_measurement_log;
}

static void rme_set_measurement_log(Object *obj, bool value, Error **errp)
{
    RmeGuest *guest = RME_GUEST(obj);

    guest->use_measurement_log = value;
}

static bool rme_get_hisi_cca_enable(Object *obj, Error **errp)
{
    RmeGuest *guest = RME_GUEST(obj);

    return guest->hisi_cca_enable;
}

static void rme_set_hisi_cca_enable(Object *obj, bool value, Error **errp)
{
    RmeGuest *guest = RME_GUEST(obj);

    guest->hisi_cca_enable = value;
}

static void rme_guest_class_init(ObjectClass *oc, void *data)
{
    object_class_property_add_str(oc, "personalization-value", rme_get_rpv,
                                  rme_set_rpv);
    object_class_property_set_description(oc, "personalization-value",
            "Realm personalization value (64 bytes encodede in base64)");

    object_class_property_add_enum(oc, "measurement-algorithm",
                                   "RmeGuestMeasurementAlgorithm",
                                   &RmeGuestMeasurementAlgorithm_lookup,
                                   rme_get_measurement_algo,
                                   rme_set_measurement_algo);
    object_class_property_set_description(oc, "measurement-algorithm",
            "Realm measurement algorithm ('sha256', 'sha512')");

    object_class_property_add_bool(oc, "measurement-log",
                                   rme_get_measurement_log,
                                   rme_set_measurement_log);
    object_class_property_set_description(oc, "measurement-log",
            "Enable/disable Realm measurement log");

    object_class_property_add_bool(oc, "hisi-cca-enable",
                                   rme_get_hisi_cca_enable,
                                   rme_set_hisi_cca_enable);
    object_class_property_set_description(oc, "hisi-cca-enable",
            "Enable/disable hisi cca");
}

static void rme_guest_init(Object *obj)
{
    if (rme_guest) {
        error_report("a single instance of RmeGuest is supported");
        exit(1);
    }
    rme_guest = RME_GUEST(obj);
    rme_guest->measurement_algo = RME_GUEST_MEASUREMENT_ALGORITHM_SHA512;
}

static void rme_guest_finalize(Object *obj)
{
}

static gint rme_compare_ram_regions(gconstpointer a, gconstpointer b)
{
    const RmeRamRegion *ra = a;
    const RmeRamRegion *rb = b;

    g_assert(ra->base != rb->base);
    return ra->base < rb->base ? -1 : 1;
}

static void rme_rom_load_notify(Notifier *notifier, void *data)
{
    RmeRamRegion *region;
    RomLoaderNotifyData *rom = data;

    if (rom->addr == -1) {
        /*
         * These blobs (ACPI tables) are not loaded into guest RAM at reset.
         * Instead the firmware will load them via fw_cfg and measure them
         * itself.
         */
        return;
    }

    region = g_new0(RmeRamRegion, 1);
    region->base = QEMU_ALIGN_DOWN(rom->addr, RME_PAGE_SIZE);
    region->size = QEMU_ALIGN_UP(rom->addr + rom->len, RME_PAGE_SIZE) - region->base;
    /*
     * TODO: double-check lifetime. Is data is still available when we measure
     * it, while writing the log. Should be fine since data is kept for the next
     * reset.
     */
    region->blob_ptr = rom->blob_ptr;

    /*
     * rme_guest->images is destroyed after ram_regions, so we can store
     * filetype even if we don't own the struct.
     */
    if (rme_guest->images) {
        region->filetype = g_hash_table_lookup(rme_guest->images, rom->name);
    }

    /*
     * The Realm Initial Measurement (RIM) depends on the order in which we
     * initialize and populate the RAM regions. To help a verifier
     * independently calculate the RIM, sort regions by GPA.
     */
    rme_guest->ram_regions = g_slist_insert_sorted(rme_guest->ram_regions,
                                                   region,
                                                   rme_compare_ram_regions);
}

int kvm_arm_rme_init(MachineState *ms)
{
    static Error *rme_mig_blocker;
    ConfidentialGuestSupport *cgs = ms->cgs;

    if (!rme_guest) {
        return 0;
    }

    if (!cgs) {
        error_report("missing -machine confidential-guest-support parameter");
        return -EINVAL;
    }

    if (!kvm_check_extension(kvm_state, KVM_CAP_ARM_RME)) {
        return -ENODEV;
    }

    if (rme_init_measurement_log(ms)) {
        return -ENODEV;
    }

    rme_guest->num_cpus = ms->smp.max_cpus;

    error_setg(&rme_mig_blocker, "RME: migration is not implemented");
    migrate_add_blocker(&rme_mig_blocker, &error_fatal);

    /*
     * The realm activation is done last, when the VM starts, after all images
     * have been loaded and all vcpus finalized.
     */
    qemu_add_vm_change_state_handler(rme_vm_state_change, NULL);

    rme_guest->rom_load_notifier.notify = rme_rom_load_notify;
    rom_add_load_notifier(&rme_guest->rom_load_notifier);

    cgs->ready = true;
    return 0;
}

void kvm_arm_rme_init_guest_ram(hwaddr base, size_t size)
{
    if (rme_guest) {
        rme_guest->init_ram.base = base;
        rme_guest->init_ram.size = size;
    }
}

void kvm_arm_rme_init_gpa_space(hwaddr highest_gpa, PCIBus *pci_bus)
{
    const unsigned int ipa_bits = 64 - clz64(highest_gpa) + 1;
    if (!rme_guest) {
        return;
     }

    rme_guest->ipa_bits = ipa_bits;
 }

int kvm_arm_rme_vcpu_init(CPUState *cs)
{
    ARMCPU *cpu = ARM_CPU(cs);

    if (rme_guest) {
        cpu->kvm_rme = true;
        cpu->kvm_init_features[0] |= (1 << KVM_ARM_VCPU_REC);
    }
    return 0;
}

int kvm_arm_rme_vm_type(MachineState *ms)
{
    if (!kvm_enabled()) {
        return 0;
    }
    if (rme_guest) {
        return KVM_VM_TYPE_ARM_REALM;
    }
    return 0;
}

Object *kvm_arm_rme_get_measurement_log(void)
{
    if (rme_guest && rme_guest->log) {
        return OBJECT(rme_guest->log);
    }
    return NULL;
}

int kvm_arm_handle_rme_dev(CPUState *cs, struct kvm_run *run)
{
    ARMCPU *cpu = ARM_CPU(cs);

    if (!cpu->kvm_rme) {
        return -EINVAL;
    }

#ifdef CONFIG_CCA_UB
    if (run->rme_dev.guest_dev_bdf & UB_EID_MARKER) {
        uint16_t phys_eid = 0;
        run->rme_dev.vfio_dev =
            get_vfio_ub_dev_eid(run->rme_dev.guest_dev_bdf & UB_EID_MASK,
                                &phys_eid);
        run->rme_dev.dev_bdf = phys_eid;
        return 0;
    }
#endif
    /* Host dev bdf is valid if the dev is passthrough via VFIO */
    run->rme_dev.vfio_dev = get_vfio_dev_bdf(run->rme_dev.guest_dev_bdf, &run->rme_dev.dev_bdf);
    return 0;
}

#ifdef CONFIG_CCA_UB
int kvm_arm_handle_ub_dev(CPUState *cs, struct kvm_run *run)
{
    ARMCPU *cpu = ARM_CPU(cs);
    uint64_t entity_eid;
    uint64_t phys_eid = 0;
    bool is_realm;

    if (!cpu->kvm_rme) {
        return -EINVAL;
    }

    entity_eid = run->ub_dev.entity_eid_lo;
    is_realm = get_vfio_ub_dev_eid_wide(entity_eid, &phys_eid);
    run->ub_dev.phys_eid_lo = phys_eid;
    run->ub_dev.phys_eid_hi = 0;
    run->ub_dev.is_realm = is_realm ? 1 : 0;
    run->ub_dev.vfio_dev = is_realm ? 1 : 0;
    return 0;
}
#endif /* CONFIG_CCA_UB */

int rme_pte_iova_to_ipa(uint64_t dev_bdf, uint64_t iova, uint64_t *ipa)
{
    struct arm_rme_pte_iova_to_ipa trans_args = {
        .host_dev_bdf = dev_bdf,
        .iova = iova,
    };
    int ret;

    ret = kvm_vm_enable_cap(kvm_state, KVM_CAP_ARM_RME, 0,
                            KVM_CAP_ARM_RME_PTE_IOVA_TO_IPA,
                            (intptr_t)&trans_args);
    if (ret) {
        return ret;
    }

    *ipa = trans_args.ipa;
    return 0;
}
