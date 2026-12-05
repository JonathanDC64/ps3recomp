# FidelityFX headers

These headers are the API headers of the AMD FidelityFX SDK 2.4.0, copied unchanged:
- ffx_api.h, ffx_api_types.h, dx12/ffx_api_dx12.h and ffx_upscale.h, for the upscaler (rsxc_ffx.inc);
- ffx_framegeneration.h, ffx_framegeneration_api_types.h and dx12/ffx_api_framegeneration_dx12.h, for frame
  generation (rsxc_fg.inc).

They are MIT licensed (the notice is at the top of each file). The folder layout is the SDK's, so their relative
includes keep working.

They are used only to call AMD's signed FidelityFX DLLs, which the player downloads and which are loaded at
run time. The DLLs are not in this repository, and nothing of AMD's is linked.
