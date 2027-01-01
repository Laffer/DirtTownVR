@rem Rebuilds src\aim_depth_dxil.h and src\air_*_dxil.h (needs dxc, e.g. from the Vulkan SDK or the Windows SDK).
dxc -T cs_6_0 -E main -O3 -Fh "%~dp0..\src\aim_depth_dxil.h" -Vn g_aimDepthDxil "%~dp0aim_depth.hlsl"
for %%s in (map dome sky water wmix lum look lblur lmix) do dxc -T ps_6_0 -E fs_%%s -O3 -Fh "%~dp0..\src\air_%%s_dxil.h" -Vn g_air_%%s "%~dp0air.hlsl"
dxc -T vs_6_0 -E vs_full -O3 -Fh "%~dp0..\src\air_vs_dxil.h" -Vn g_air_vs "%~dp0air.hlsl"
