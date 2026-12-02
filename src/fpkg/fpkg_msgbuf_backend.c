#include "fpkg_msgbuf_backend.h"
#include "fpkg_msgbuf_layout.h"
#include "fpkg_msgbuf_profile.h"
#include "a53_transport.h"
#include "fpkg_bootstrap_common.h"
#include <ps5/klog.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "utils.h"

#include "fpkg_msgbuf_code_stock.inc"
#include "fpkg_msgbuf_restore_stock.inc"
_Static_assert(sizeof(fpkg_msgbuf_13plus_code_stock) ==
                   MSGBUF_SHARED_BT_PINNED_SIZE,
               "13.60 retail/testkit pinned GET_BACKTRACE code size");
_Static_assert(sizeof(fpkg_msgbuf_1360_devkit_code_stock) ==
                   MSGBUF_SHARED_BT_PINNED_SIZE,
               "13.60 devkit pinned GET_BACKTRACE code size");

extern uint64_t sceKernelReadTsc(void);
extern const uint8_t fpkg_msgbuf_blob_common_start[];
extern const uint8_t fpkg_msgbuf_blob_common_end[];

_Static_assert(FPKG_BOOTSTRAP_RECORD_COUNT == FPKG_MSGBUF_RECORD_COUNT,
               "MSGBUF worker record count");
_Static_assert(sizeof(struct fpkg_bootstrap_record) == 16,
               "MSGBUF record ABI");

_Static_assert(MSGBUF_NEW_TABLE_PUBLISH_SIZE_1160 == 0x18U &&
               MSGBUF_NEW_TABLE_PUBLISH_SIZE_1200 == 0x18U &&
               MSGBUF_NEW_TABLE_SNAPSHOT_PREFIX >=
                   MSGBUF_SHARED_BT_PREFIX_SIZE + 0x20U &&
               MSGBUF_NEW_TABLE_SNAPSHOT_PREFIX + 0x18U + 0x117U <
                   MSGBUF_NEW_TABLE_SNAPSHOT_SIZE &&
               MSGBUF_NEW_TABLE_PUBLISH_OFF_1200 -
                   MSGBUF_NEW_TABLE_SNAPSHOT_PREFIX +
                   MSGBUF_NEW_TABLE_SNAPSHOT_SIZE <=
                   MSGBUF_NEW_TABLE_READ_LANDING_OFF &&
               MSGBUF_NEW_TABLE_READ_LANDING_OFF < 0x2000U,
               "11.60+ table publication suffix bounds");
_Static_assert(MSGBUF_NEW_WORKER_VA_1160 + MSGBUF_NEW_MAX_LANDING_SPAN <=
                   0x123000U &&
               MSGBUF_NEW_WORKER_VA_1200 + MSGBUF_NEW_MAX_LANDING_SPAN <=
                   0x124000U,
               "11.60+ GET_MSGBUF worker must fit dev text page tail");
_Static_assert(MSGBUF_NEW_WORKER_VA_1160 - MSGBUF_DECI_PREFIX_SIZE >=
                   0x1225a0U &&
               MSGBUF_NEW_WORKER_VA_1200 - MSGBUF_DECI_PREFIX_SIZE >=
                   0x1235a0U,
               "GET_MSGBUF response must start after the dev text image");
_Static_assert(MSGBUF_NEW_WORKER_VA_12_13_DEVKIT -
                   MSGBUF_DECI_PREFIX_SIZE >= 0x12459dU + 0x80U &&
               MSGBUF_NEW_WORKER_VA_12_13_DEVKIT +
                   MSGBUF_SHARED_BT_UPLOAD_SIZE + 0x8cU <= 0x125000U,
               "12.x/13.x devkit worker and DMA spill must fit mapped text tail");
_Static_assert(MSGBUF_NEW_HOOK_STOCK_SIZE ==
                   MSGBUF_DECI_PREFIX_SIZE + MSGBUF_NEW_MAX_TEXT_SIZE +
                       1U &&
               MSGBUF_NEW_MAX_TEXT_SIZE >= MSGBUF_NEW_TABLE_BODY_SIZE &&
               (MSGBUF_NEW_HOOK_STOCK_SIZE & 7U) == 0,
               "GET_BACKTRACE table and bounded response restore span");
_Static_assert(MSGBUF_SHARED_BT_HOOK_STOCK_SIZE >=
                   MSGBUF_SHARED_BT_PREFIX_SIZE +
                       MSGBUF_SHARED_BT_MAX_TEXT_SIZE + 1U &&
               MSGBUF_SHARED_BT_UPLOAD_SIZE ==
                   MSGBUF_SHARED_BT_BLOB_SIZE &&
               MSGBUF_SHARED_BT_UPLOAD_SIZE <= MSGBUF_NEW_MAX_LANDING_SPAN &&
               MSGBUF_NEW_WORKER_VA_1160 +
                   MSGBUF_SHARED_BT_UPLOAD_SIZE <= 0x123000U &&
               MSGBUF_NEW_WORKER_VA_1200 +
                   MSGBUF_SHARED_BT_UPLOAD_SIZE <= 0x124000U &&
               ((MSGBUF_SHARED_BT_HOOK_PA -
                 MSGBUF_SHARED_BT_PREFIX_SIZE) & 7U) == 0 &&
               MSGBUF_SHARED_BT_BODY_SIZE ==
                   MSGBUF_ALIGNED_BT_BODY_SIZE +
                   MSGBUF_SHARED_BT_PAD_SIZE &&
               MSGBUF_SHARED_BT_BLOB_SIZE <= MSGBUF_NEW_MAX_LANDING_SPAN &&
               MSGBUF_SHARED_BT_MAX_TEXT_SIZE >= MSGBUF_SHARED_BT_BODY_SIZE &&
               MSGBUF_SHARED_BT_HOOK_VA +
                   MSGBUF_SHARED_BT_MAX_TEXT_SIZE + 1U <= 0x111768U &&
               (MSGBUF_SHARED_BT_HOOK_STOCK_SIZE & 7U) == 0 &&
               (MSGBUF_1200_BT_HOOK_STOCK_SIZE & 7U) == 4U &&
               MSGBUF_SHARED_BT_HOOK_VA - MSGBUF_SHARED_BT_PREFIX_SIZE +
                   MSGBUF_SHARED_BT_HOOK_STOCK_SIZE == 0x111768U &&
               0x1115f0U - MSGBUF_DECI_PREFIX_SIZE +
                   MSGBUF_1200_BT_HOOK_STOCK_SIZE == 0x111764U,
               "13.00+ GET_BACKTRACE code restore layout");

struct msgbuf_layout {
    uint64_t worker_va, worker_pa, dispatch_pa, handler_va;
    uint64_t table_pa, publish_pa;
    uint64_t msgbuf_handler_va, read_memory_handler_va, response_va;
    uint32_t upload_size, body_size, hook_stock_size;
    uint32_t publish_size;
    uint32_t hook_prefix_size, hook_pad_size;
    const uint8_t *pinned_hook_stock;
    const uint8_t *restore_hook_stock;
};

static int msgbuf_layout_for(const struct fpkg_msgbuf_address_profile *profile,
                             struct msgbuf_layout *out) {
    const uint32_t firmware = profile->firmware;
    const enum fpkg_target_type target = profile->target;
    memset(out, 0, sizeof(*out));
    if (firmware == 0x13600000U) {
        const int devkit = target == FPKG_TARGET_DEVKIT;
        out->worker_va = profile->worker_va;
        out->worker_pa = out->worker_va + 0x87f00000ULL;
        out->handler_va = profile->handler_va;
        out->msgbuf_handler_va = profile->msgbuf_handler_va;
        out->read_memory_handler_va = profile->read_memory_handler_va;
        out->response_va = profile->response_va;
        out->dispatch_pa = profile->dispatch_entry_va + 0x87f00018ULL;
        out->publish_pa = out->dispatch_pa - 0x10U;
        out->publish_size = MSGBUF_NEW_TABLE_PUBLISH_SIZE_1200;
        out->table_pa = out->handler_va + 0x87f00000ULL;
        out->upload_size = MSGBUF_SHARED_BT_UPLOAD_SIZE;
        out->body_size = MSGBUF_SHARED_BT_BODY_SIZE;
        out->hook_stock_size = MSGBUF_SHARED_BT_HOOK_STOCK_SIZE;
        out->hook_prefix_size = MSGBUF_SHARED_BT_PREFIX_SIZE;
        out->hook_pad_size = MSGBUF_SHARED_BT_PAD_SIZE;
        out->pinned_hook_stock = devkit ?
            fpkg_msgbuf_1360_devkit_code_stock :
            fpkg_msgbuf_13plus_code_stock;
        out->restore_hook_stock = devkit ?
            fpkg_msgbuf_restore_stock_1360_devkit :
            fpkg_msgbuf_restore_stock_13plus;
        return 1;
    }
    return 0;
}

static int read_dispatch_window(uint32_t firmware,
                                const struct msgbuf_layout *layout,
                                uint8_t *window) {
    const uint32_t size = MSGBUF_NEW_TABLE_SNAPSHOT_SIZE;
    const int rc = a53_transport_msgbuf_read_window(
        firmware, layout->publish_pa - MSGBUF_NEW_TABLE_SNAPSHOT_PREFIX,
        window, size);
    if (rc != 0) {
        klog_printf("kstuff-ng: fpkg: [!] GET_BACKTRACE table window read failed: rc=%d size=0x%x\n",
               rc, size);
        return -1;
    }
    if (layout->dispatch_pa < layout->publish_pa ||
        layout->dispatch_pa - layout->publish_pa >
            layout->publish_size - sizeof(uint64_t))
        return -1;
    const size_t entry_off = MSGBUF_NEW_TABLE_SNAPSHOT_PREFIX +
        (size_t)(layout->dispatch_pa - 0x18U - layout->publish_pa);
    if (entry_off != MSGBUF_NEW_TABLE_SNAPSHOT_PREFIX - 8U)
        return -1;
    uint64_t command_type, command_size, stock_handler;
    memcpy(&command_type, window + entry_off + 8, 8);
    memcpy(&command_size, window + entry_off + 0x10, 8);
    memcpy(&stock_handler, window + entry_off + 0x18, 8);
    if (command_type != 0x01050030U || command_size != 0x28U ||
        stock_handler != layout->handler_va) {
        klog_printf("kstuff-ng: fpkg: [!] GET_BACKTRACE table entry mismatch: type=0x%llx "
               "size=0x%llx handler=0x%llx\n",
               (unsigned long long)command_type,
               (unsigned long long)command_size,
               (unsigned long long)stock_handler);
        return -1;
    }
    const uint32_t types[2] = {0x01040021U, 0x01190201U};
    const uint64_t handlers[2] = {layout->read_memory_handler_va,
                                  layout->msgbuf_handler_va};
    const size_t offsets[2] = {entry_off - 0x40U,
                               entry_off + 0x20U};
    for (unsigned i = 0; i < 2; ++i) {
        memcpy(&command_type, window + offsets[i] + 8, 8);
        memcpy(&command_size, window + offsets[i] + 0x10, 8);
        memcpy(&stock_handler, window + offsets[i] + 0x18, 8);
        if (command_type != types[i] || command_size != 0x28U ||
            stock_handler != handlers[i]) {
            klog_printf("kstuff-ng: fpkg: [!] A53 dispatch entry %u mismatch: type=0x%llx "
                   "size=0x%llx handler=0x%llx\n", i,
                   (unsigned long long)command_type,
                   (unsigned long long)command_size,
                   (unsigned long long)stock_handler);
            return -1;
        }
    }
    uint32_t terminator;
    memcpy(&terminator, window + entry_off + 0x68U, sizeof(terminator));
    if (terminator != 0x01ffffffU) {
        klog_printf("kstuff-ng: fpkg: [!] A53 dispatch terminator mismatch: 0x%08x\n", terminator);
        return -1;
    }
    return 0;
}

static int msgbuf_install(void *context,
                           const struct fpkg_bootstrap_record *records,
                           uint32_t count) {
    const struct fpkg_msgbuf_address_profile *profile = context;
    if (!profile || !records ||
        count != FPKG_BOOTSTRAP_RECORD_COUNT)
        return -1;
    const size_t blob_size = (uintptr_t)fpkg_msgbuf_blob_common_end -
                            (uintptr_t)fpkg_msgbuf_blob_common_start;
    struct msgbuf_layout ml;
    if (!msgbuf_layout_for(profile, &ml))
        return -1;
    const int code_only = MSGBUF_CODE_ONLY_FIRMWARE(profile->firmware);
    const size_t upload_size = ml.upload_size;
    uint8_t *blob = NULL;
    uint8_t *dispatch_window = NULL;
    uint8_t *deci_payload = NULL;
    int result = FPKG_PATCH_FAILURE;
    if (!fpkg_bootstrap_profile_valid(
            ml.worker_va, ml.worker_pa, ml.handler_va,
            code_only ? ml.table_pa : ml.dispatch_pa,
            (uint32_t)upload_size, !code_only) ||
        blob_size != MSGBUF_SHARED_BT_BLOB_SIZE ||
        upload_size > 0x1000U)
        return -1;
    const struct fpkg_bootstrap_address_range ranges[] = {
        {0x04e00000ULL, 0x04f00000ULL},
        {0x06400000ULL, 0x06500000ULL},
    };
    uint32_t invalid_index;
    if (!fpkg_bootstrap_validate_records(records, count, ranges,
            sizeof(ranges) / sizeof(ranges[0]), &invalid_index)) {
        klog_printf("kstuff-ng: fpkg: [!] MSGBUF record %u has an unexpected IO-regime VA 0x%lx\n",
               invalid_index,
               (unsigned long)records[invalid_index].address);
        return -1;
    }
    /* The transport's initial IODUMP is complete. Wait once before the
     * first GET_MSGBUF operation: table snapshot on 12.x, worker upload
     * on code-hook firmware. */
    if (a53_transport_msgbuf_wait_quiet() != 0) {
        klog_printf("kstuff-ng: fpkg: [!] MDSR did not stabilize before GET_MSGBUF\n");
        return FPKG_PATCH_FAILURE;
    }
    blob = calloc(1, upload_size);
    if (!blob)
        goto out;
    {
        /* The ELF carries the stock code bytes. No GET_MSGBUF snapshot
         * may write diagnostic spill beside the code landing. */
        const uint8_t *hook_stock = ml.restore_hook_stock;
        if (memcmp(hook_stock + ml.hook_pad_size,
                   ml.pinned_hook_stock, MSGBUF_SHARED_BT_PINNED_SIZE) != 0) {
            klog_printf("kstuff-ng: fpkg: [!] GET_BACKTRACE embedded stock mismatch\n");
            goto out;
        }
        uint64_t stock_code;
        memcpy(&stock_code, hook_stock + ml.hook_prefix_size, 8);
        if (stock_code != 0xa9137bfdd10643ffULL) {
            klog_printf("kstuff-ng: fpkg: [!] GET_BACKTRACE stock prologue mismatch\n");
            goto out;
        }
        if (!code_only) {
            dispatch_window = malloc(MSGBUF_NEW_TABLE_SNAPSHOT_SIZE);
            if (!dispatch_window ||
                read_dispatch_window(profile->firmware, &ml,
                                     dispatch_window) != 0)
                goto out;
        }
    }
    const uint32_t request_bytes = sizeof(struct fpkg_bootstrap_deci_plan) +
        (code_only ? 0U : MSGBUF_NEW_TABLE_SNAPSHOT_SIZE);
    deci_payload = malloc(request_bytes);
    if (!deci_payload)
        goto out;
    const uint64_t nonce = sceKernelReadTsc() ^
        ((uint64_t)profile->firmware << 24) ^ profile->stub_pa;
    fpkg_bootstrap_stage_deci_plan(
        (struct fpkg_bootstrap_deci_plan *)deci_payload, nonce, records);
    if (!code_only)
        memcpy(deci_payload + sizeof(struct fpkg_bootstrap_deci_plan),
               dispatch_window, MSGBUF_NEW_TABLE_SNAPSHOT_SIZE);
    memcpy(blob, fpkg_msgbuf_blob_common_start, blob_size);
    const struct fpkg_bootstrap_worker_config worker_config = {
        .request_bytes = request_bytes,
        .response_va = ml.response_va,
        .restore_words = code_only ? 0 :
                         MSGBUF_NEW_TABLE_SNAPSHOT_SIZE / 8,
        .restore_va = code_only ? 0 :
                      ml.publish_pa - 0x87f00000ULL -
                          MSGBUF_NEW_TABLE_SNAPSHOT_PREFIX,
    };
    memcpy(blob + FPKG_BOOTSTRAP_WORKER_CONFIG_OFF,
           &worker_config, sizeof(worker_config));

    /* GET_MSGBUF targets the verified executable tail. */
    result = FPKG_PATCH_REBOOT_REQUIRED;
    int sent;
    sent = a53_transport_msgbuf_far_write(profile->firmware,
                                           ml.worker_pa, blob,
                                           (uint32_t)upload_size,
                                           (uint32_t)upload_size);
    if (sent != 0) {
        if (sent == -2) {
            klog_printf("kstuff-ng: fpkg: [!] GET_MSGBUF upload preflight rejected the landing\n");
            result = FPKG_PATCH_FAILURE;
            goto out;
        }
        klog_printf("kstuff-ng: fpkg: [!] GET_MSGBUF worker upload failed; reboot before another attempt\n");
        goto out;
    }
    {
        const uint64_t worker_dispatch = ml.worker_va;
        if (code_only) {
            const uint8_t *hook_stock = ml.restore_hook_stock;
            uint8_t code_body[MSGBUF_SHARED_BT_BODY_SIZE];
            const int64_t delta = (int64_t)ml.worker_va -
                                  (int64_t)ml.handler_va;
            if ((delta & 3) != 0 || delta < -(1LL << 27) ||
                delta >= (1LL << 27)) {
                klog_printf("kstuff-ng: fpkg: [!] GET_BACKTRACE branch target out of range\n");
                goto out;
            }
            memcpy(code_body, hook_stock + MSGBUF_DECI_PREFIX_SIZE,
                   ml.body_size);
            const uint32_t branch = 0x14000000U |
                ((uint32_t)(delta / 4) & 0x03ffffffU);
            memcpy(code_body + ml.hook_pad_size, &branch, sizeof(branch));
            klog_printf("kstuff-ng: fpkg: Writing GET_BACKTRACE code jump: "
                        "payload 0x%x B, jump 4 B\n", ml.body_size);
            if (a53_transport_msgbuf_publish_data(profile->firmware,
                    ml.table_pa, code_body, ml.body_size) != 0) {
                klog_printf("kstuff-ng: fpkg: [!] GET_BACKTRACE code jump write failed; reboot before retry\n");
                goto out;
            }
        }
        if (!code_only) {
            /* This body preserves the type, size, and handler. The
             * worker restores the full live dispatch window. */
            const size_t entry_off =
                (size_t)(ml.dispatch_pa - 0x18U - ml.publish_pa);
            uint8_t *entry = dispatch_window +
                MSGBUF_NEW_TABLE_SNAPSHOT_PREFIX + entry_off;
            memcpy(entry + 0x18U, &worker_dispatch,
                   sizeof(worker_dispatch));
            klog_printf("kstuff-ng: fpkg: Writing GET_BACKTRACE handler: "
                        "table 0x%x B, pointer 8 B, worker VA 0x%llx\n",
                        ml.publish_size,
                        (unsigned long long)worker_dispatch);
            if (a53_transport_msgbuf_publish_data(profile->firmware,
                    ml.publish_pa,
                    dispatch_window + MSGBUF_NEW_TABLE_SNAPSHOT_PREFIX,
                    ml.publish_size) != 0) {
                klog_printf("kstuff-ng: fpkg: [!] GET_BACKTRACE table write failed; reboot before retry\n");
                goto out;
            }
        }
        /* Issue both lane requests before the first worker call.
         * Neither parsed result gates the install. */
        if (!code_only) {
            klog_printf("kstuff-ng: fpkg: Pre-worker READ_MEMORY: probing lane0 and lane1\n");
            const int lane0_read =
                a53_transport_msgbuf_core0_cache_sync_quiet(profile->firmware);
            const int lane1_read =
                a53_transport_msgbuf_core1_cache_sync_quiet(profile->firmware);
            klog_printf("kstuff-ng: fpkg: Pre-worker READ_MEMORY (ignored): lane0=%d lane1=%d\n",
                   lane0_read, lane1_read);
        }
    }
    struct fpkg_bootstrap_worker_result reply;
    const int invoked = a53_transport_msgbuf_invoke_backtrace(
        profile->firmware, deci_payload, request_bytes, nonce, &reply);
    if (invoked != 0) {
        goto out;
    }
    const struct fpkg_bootstrap_result outcome =
        fpkg_bootstrap_result_from_worker(&reply);
    const int completed = code_only ? outcome.hook_live : outcome.restored;
    if (!fpkg_bootstrap_result_valid(&outcome, count,
            code_only ? FPKG_BOOTSTRAP_MSGBUF_CODE :
                        FPKG_BOOTSTRAP_MSGBUF_TABLE)) {
        const char *fault = reply.status == 2 ? "invalid record VA" :
                            reply.status == 7 ? "stage-1 VA translation" :
                            reply.status == 10 ? "stage-3 write translation" :
                                                 NULL;
        klog_printf("kstuff-ng: fpkg: Worker check failed: status %u, "
                    "verified %u/%u, hook complete %d\n",
                    reply.status, reply.verified, count, completed);
        notify("Worker check failed: status %u, "
                               "verified %u/%u, hook complete %d",
                               reply.status, reply.verified, count,
                               completed);
        klog_printf("kstuff-ng: fpkg: [!] MSGBUF stopped: status=%u record=%u verified=%u completed=%d\n",
               reply.status, reply.index, reply.verified, completed);
        if (fault)
            klog_printf("kstuff-ng: fpkg: [!] MSGBUF worker fault: %s\n", fault);
        if (reply.index < count) {
            const struct fpkg_bootstrap_record *record = &records[reply.index];
        klog_printf("kstuff-ng: fpkg: [!] MSGBUF record VA=0x%lx stock=0x%08x replacement=0x%08x\n",
                   (unsigned long)record->address, record->expected,
               record->replacement);
        }
        goto out;
    }
    klog_printf("kstuff-ng: fpkg: Worker check passed: %u/%u records, %s\n",
                reply.verified, count,
                code_only ? "code hook active" : "table restored");
    result = FPKG_PATCH_SUCCESS;
out:
    free(dispatch_window);
    free(deci_payload);
    free(blob);
    return result;
}

int fpkg_msgbuf_enable(struct fpkg_patch_transport *transport,
                       uint32_t firmware, enum fpkg_target_type target) {
    if (!transport ||
        (target != FPKG_TARGET_RETAIL && target != FPKG_TARGET_TESTKIT &&
         target != FPKG_TARGET_DEVKIT))
        return -1;
    const struct fpkg_msgbuf_address_profile *profile =
        fpkg_msgbuf_address_profile_for(firmware, target);
    if (!profile)
        return -1;
    transport->context = (void *)profile;
    transport->install_bootstrap = msgbuf_install;
    transport->bootstrap_write_backend = 0;
    return 0;
}
