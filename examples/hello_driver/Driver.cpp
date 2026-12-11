#include "xyddk.h"
#include "CRT.h"
#include "bstd/Boot_Vector.hpp"
#include "bstd/Boot_SpinLock.hpp"

static bstd::spin_lock g_DriverLock;

XYOS_INIT XyDriverEntry(XYOS_DRIVER_OBJECT* DriverObject)
{
    (void)DriverObject;
    CallGlobalConstructors();

    bstd::spin_lock_guard guard(g_DriverLock);
    bstd::vector<UINT64> ids;
    ids.push_back(XyGetCurrentTid());

    XyDbgPrint("[hello_driver] XyWdk v2.3.0 + XyCRT + bstd 就绪, TID=%llu\n",
               (unsigned long long)ids[0]);
    return XYOS_SUCCESS;
}

extern "C" void XyDriverUnload(XYOS_DRIVER_OBJECT* DriverObject)
{
    (void)DriverObject;
    XyDbgPrint("[hello_driver] 驱动安全卸载完成。\n");
}
