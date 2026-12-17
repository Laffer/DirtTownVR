@rem Rebuilds src\aim_depth_dxil.h from shaders\aim_depth.hlsl (needs dxc, e.g. from the Vulkan SDK or the Windows SDK).
dxc -T cs_6_0 -E main -O3 -Fh "%~dp0..\src\aim_depth_dxil.h" -Vn g_aimDepthDxil "%~dp0aim_depth.hlsl"
