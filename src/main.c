
#include <stdint.h>
#include <pthread.h>
#include <unistd.h>
#include <ps5/payload.h>
#include <ps5/kernel.h>
#include <ps5/klog.h>

#include "../include/r0gdb-bootstrap.h"
#include "fpkg/fpkg_manager.h"

int core_main(void* ds, int a, int b, uintptr_t c, uintptr_t d);

int patch_app_db(void);
int start_shellui_patch_thread(void);


int sceKernelSetProcessName(const char *name);

int main(void)
{
    sceKernelSetProcessName("kstuff.elf");
    payload_args_t* args = payload_get_args();
    if(!args)
    {
        klog_printf("kstuff-ng: no payload args\n");
        return 1;
    }
    klog_printf("kstuff-ng: args ok rwpair=%d/%d kpipe=%p\n",
                args->rwpair[0], args->rwpair[1], (void*)args->kpipe_addr);

    uint32_t fw = kernel_get_fw_version() >> 16;
    if(fw != 0x1360U)
    {
        klog_printf("kstuff-ng: unsupported firmware 0x%04x (13.60-only build)\n", fw);
        return 1;
    }

    struct r0gdb_bootstrap bootstrap;
    bootstrap.magic = R0GDB_BOOTSTRAP_MAGIC;
    bootstrap.rwpipe[0] = args->rwpipe[0];
    bootstrap.rwpipe[1] = args->rwpipe[1];
    bootstrap.kpipe_addr = args->kpipe_addr;
	
	int fpkg_supported = fpkg_manager_firmware_supported();
    if(fpkg_supported)
    {
        klog_printf("kstuff-ng: preparing FPKG resume gate\n");
        int fpkg_resume_gate_rv = fpkg_manager_prepare_resume_gate();
        klog_printf("kstuff-ng: fpkg_manager_prepare_resume_gate -> %d\n", fpkg_resume_gate_rv);
        if(fpkg_resume_gate_rv)
            return 1;

        klog_printf("kstuff-ng: installing FPKG patch (before core)\n");
        int fpkg_install_rv = fpkg_manager_install_initial();
        klog_printf("kstuff-ng: fpkg_manager_install_initial -> %d\n", fpkg_install_rv);
    }
    else
        klog_printf("kstuff-ng: FPKG/resume disabled for this firmware/build\n");

    klog_printf("kstuff-ng: entering core_main\n");
    int rv = core_main(args->sys_dynlib_dlsym,
                       args->rwpair[0], args->rwpair[1],
                       (uintptr_t)&bootstrap,
                       args->kdata_base_addr);
    klog_printf("kstuff-ng: core_main returned %d\n", rv);
    if(rv != 0)
        return rv;

    if(args->payloadout && *args->payloadout != 0)
    {
        klog_printf("kstuff-ng: core/hook initialization failed; power monitor not started\n");
        return 1;
    }

    int fpkg_monitor_rv = 0;
    if(fpkg_supported)
    {
        klog_printf("kstuff-ng: starting FPKG power monitor\n");
        fpkg_monitor_rv = fpkg_manager_start_power_monitor();
        klog_printf("kstuff-ng: fpkg_manager_start_power_monitor -> %d\n", fpkg_monitor_rv);
    }

    if(args->payloadout && *args->payloadout == 0)
    {
        klog_printf("kstuff-ng: patching app db\n");
        int db_rv = patch_app_db();
        *args->payloadout = db_rv;
        klog_printf("kstuff-ng: patch_app_db -> %d\n", db_rv);
    }

    klog_printf("kstuff-ng: main tid=%lu\n", (unsigned long)pthread_self());
    klog_printf("kstuff-ng: shellui patch thread\n");
    int shellui_rv = start_shellui_patch_thread();
    klog_printf("kstuff-ng: start_shellui_patch_thread -> %d\n", shellui_rv);

    if(fpkg_monitor_rv)
    {
        klog_printf("kstuff-ng: running FPKG power monitor on main thread\n");
        fpkg_manager_run_power_monitor();
    }

    /* The SDK unloads payload code when main returns. Both workers live here. */
    for(;;)
        sleep(3600);
}
