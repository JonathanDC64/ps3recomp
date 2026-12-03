# FidelityFX headers

These four headers are the API headers of the AMD FidelityFX SDK 2.4.0 (ffx_api.h, ffx_api_types.h,
dx12/ffx_api_dx12.h, ffx_upscale.h), copied unchanged. They are MIT licensed (the notice is at the top of
each file). The folder layout is the SDK's, so their relative includes keep working.

They are used only to call AMD's signed FidelityFX DLLs, which the player downloads and which are loaded at
run time (rsxc_ffx.inc). The DLLs are not in this repository, and nothing of AMD's is linked.
