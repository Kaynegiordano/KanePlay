fxc /T vs_5_0 /O3 /Fo d3d11_vertex.fxc d3d11_vertex.hlsl

fxc /T ps_5_0 /O3 /Fo d3d11_overlay_pixel.fxc d3d11_overlay_pixel.hlsl
fxc /T ps_5_0 /O3 /Fo d3d11_yuv420_pixel.fxc d3d11_yuv420_pixel.hlsl
fxc /T ps_5_0 /O3 /Fo d3d11_ayuv_pixel.fxc d3d11_ayuv_pixel.hlsl
fxc /T ps_5_0 /O3 /Fo d3d11_y410_pixel.fxc d3d11_y410_pixel.hlsl

fxc /T ps_5_0 /O3 /Fo d3d11_fi_blit_pixel.fxc d3d11_fi_blit_pixel.hlsl
fxc /T ps_5_0 /O3 /Fo d3d11_fi_interp_pixel.fxc d3d11_fi_interp_pixel.hlsl
fxc /T cs_5_0 /O3 /Fo d3d11_fi_pyramid_cs.fxc d3d11_fi_pyramid_cs.hlsl
fxc /T cs_5_0 /O3 /Fo d3d11_fi_motion_cs.fxc d3d11_fi_motion_cs.hlsl
fxc /T cs_5_0 /O3 /Fo d3d11_fi_filter_cs.fxc d3d11_fi_filter_cs.hlsl

dxc -T cs_6_0 -E main -O3 -Qstrip_debug -Qstrip_reflect -Fo vfg\VfgAmdMedPreprocess.dxil vfg\VfgAmdMedPreprocess.hlsl
dxc -T cs_6_0 -E main -O3 -Qstrip_debug -Qstrip_reflect -Fo vfg\VfgAmdMedWindowAttn.dxil vfg\VfgAmdMedWindowAttn.hlsl
dxc -T cs_6_6 -E main -enable-16bit-types -O3 -Qstrip_debug -Qstrip_reflect -Fo vfg\VfgAmdMedWindowAttnSm66.dxil vfg\VfgAmdMedWindowAttnSm66.hlsl
dxc -T cs_6_0 -E main -O3 -Qstrip_debug -Qstrip_reflect -Fo vfg\VfgAmdMedExactGelu.dxil vfg\VfgAmdMedExactGelu.hlsl
dxc -T cs_6_0 -E main -O3 -Qstrip_debug -Qstrip_reflect -Fo vfg\VfgAmdMedMidWarp.dxil vfg\VfgAmdMedMidWarp.hlsl
dxc -T cs_6_0 -E main -O3 -Qstrip_debug -Qstrip_reflect -Fo vfg\VfgAmdMedFinalWarp.dxil vfg\VfgAmdMedFinalWarp.hlsl
dxc -T cs_6_0 -E main -O3 -Qstrip_debug -Qstrip_reflect -Fo vfg\VfgAmdShotChange.dxil vfg\VfgAmdShotChange.hlsl

dxc -T cs_6_0 -E main -O3 -Qstrip_debug -Qstrip_reflect -Fo xess\XessFlowLuma.dxil xess\XessFlowLuma.hlsl
dxc -T cs_6_0 -E main -O3 -Qstrip_debug -Qstrip_reflect -Fo xess\XessFlowSearch.dxil xess\XessFlowSearch.hlsl
dxc -T cs_6_0 -E main -O3 -Qstrip_debug -Qstrip_reflect -Fo xess\XessFlowSmooth.dxil xess\XessFlowSmooth.hlsl
dxc -T cs_6_0 -E main -O3 -Qstrip_debug -Qstrip_reflect -Fo xess\XessFlowValidate.dxil xess\XessFlowValidate.hlsl