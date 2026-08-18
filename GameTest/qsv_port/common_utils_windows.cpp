#include "../c99defs.h"
#include "common_utils.h"
#include "common_directx11.h"
#include "qsv_port_logging.h"

#include <dxgi1_2.h>
#include <intrin.h>
#include <inttypes.h>

/* =======================================================
 * Windows implementation of OS-specific utility functions
 */

namespace {

void ConfigureLoader(mfxLoader loader, bool allowSoftware = false)
{
	mfxConfig cfg = MFXCreateConfig(loader);
	if (!cfg)
		return;

	mfxVariant impl = {};

	if (allowSoftware) {
		impl.Type = MFX_VARIANT_TYPE_U32;
		impl.Data.U32 = MFX_IMPL_TYPE_SOFTWARE;
		MFXSetConfigFilterProperty(cfg, (const mfxU8 *)"mfxImplDescription.Impl", impl);
	} else {
		impl.Type = MFX_VARIANT_TYPE_U32;
		impl.Data.U32 = MFX_IMPL_TYPE_HARDWARE;
		MFXSetConfigFilterProperty(cfg, (const mfxU8 *)"mfxImplDescription.Impl", impl);

		impl.Data.U32 = INTEL_VENDOR_ID;
		MFXSetConfigFilterProperty(cfg, (const mfxU8 *)"mfxImplDescription.VendorID", impl);

		impl.Data.U32 = MFX_ACCEL_MODE_VIA_D3D11;
		MFXSetConfigFilterProperty(cfg, (const mfxU8 *)"mfxImplDescription.AccelerationMode", impl);
	}
}

}

mfxStatus Initialize(mfxVersion ver,
	     mfxSession *pSession,
	     mfxFrameAllocator *pmfxAllocator,
	     mfxHDL *deviceHandle,
	     bool bCreateSharedHandles,
	     enum qsv_codec codec,
	     void **data,
	     bool allowSoftware)
{
	UNUSED_PARAMETER(ver);
	UNUSED_PARAMETER(codec);
	UNUSED_PARAMETER(data);

	if (!pSession)
		return MFX_ERR_NULL_PTR;

	mfxLoader loader = MFXLoad();
	if (!loader)
		return MFX_ERR_UNKNOWN;

	ConfigureLoader(loader, allowSoftware);

	mfxStatus sts = MFXCreateSession(loader, 0, pSession);
	MSDK_CHECK_RESULT(sts, MFX_ERR_NONE, sts);

	if (pmfxAllocator && !allowSoftware) {
		mfxHDL handle = (deviceHandle && *deviceHandle) ? *deviceHandle : nullptr;
		sts = CreateHWDevice(*pSession, &handle, NULL, bCreateSharedHandles);
		MSDK_CHECK_RESULT(sts, MFX_ERR_NONE, sts);

		sts = MFXVideoCORE_SetHandle(*pSession, DEVICE_MGR_TYPE, handle);
		MSDK_CHECK_RESULT(sts, MFX_ERR_NONE, sts);

		pmfxAllocator->pthis = *pSession;
		pmfxAllocator->Alloc = simple_alloc;
		pmfxAllocator->Free = simple_free;
		pmfxAllocator->Lock = simple_lock;
		pmfxAllocator->Unlock = simple_unlock;
		pmfxAllocator->GetHDL = simple_gethdl;

		sts = MFXVideoCORE_SetFrameAllocator(*pSession, pmfxAllocator);
		MSDK_CHECK_RESULT(sts, MFX_ERR_NONE, sts);

		if (deviceHandle)
			*deviceHandle = handle;
	}

	return sts;
}

void Release()
{
	CleanupHWDevice();
}

void ReleaseSessionData(void *) {}

void mfxGetTime(mfxTime *timestamp)
{
	QueryPerformanceCounter(timestamp);
}

double TimeDiffMsec(mfxTime tfinish, mfxTime tstart)
{
	static LARGE_INTEGER tFreq = {0};

	if (!tFreq.QuadPart)
		QueryPerformanceFrequency(&tFreq);

	double freq = (double)tFreq.QuadPart;
	return 1000.0 * ((double)tfinish.QuadPart - (double)tstart.QuadPart) / freq;
}

void util_cpuid(int cpuinfo[4], int flags)
{
	__cpuid(cpuinfo, flags);
}

void check_adapters(struct adapter_info *adapter_list, size_t *adapter_count)
{
	if (!adapter_list || !adapter_count || *adapter_count == 0)
		return;

	adapter_list[0].is_intel = true;
	adapter_list[0].is_dgpu = false;
	adapter_list[0].supports_av1 = true;
	adapter_list[0].supports_hevc = true;
	*adapter_count = 1;
}
