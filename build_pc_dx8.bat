@echo off
REM Native Windows (x86) debug build of the PS1 core + DX8-style HARDWARE renderer
REM via Direct3D 9. This is the PC twin of the Xbox DX8 build: it runs the SAME
REM renderer glue (xbox\xbox_gpu_dx8_glue.c) as the console, only the device backend
REM differs (pc\pc_gpu_d3d9.cpp here vs xbox\xbox_gpu_dx8.cpp on the NV2A). Lets us
REM debug the HW render path on PC with a real debugger + PIX/RenderDoc, free of the
REM software renderer (build_pc.bat) and free of NV2A hardware quirks.
REM 32-bit because the lightrec/lightning JIT backend targets x86-32.
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars32.bat" >nul

set ROOT=H:\OG XBOX Port\SSB\PS1 Emu
set PR=%ROOT%\third_party\pcsx_rearmed
set OUT=%TEMP%\pcobj_dx8
if not exist "%OUT%" mkdir "%OUT%"
del /q "%OUT%\*.obj" >nul 2>&1

set INC=/I "%PR%\libpcsxcore" /I "%PR%\libpcsxcore\new_dynarec" /I "%PR%\include" /I "%PR%" /I "%PR%\plugins\gpulib" /I "%PR%\plugins\gpu_unai" /I "%PR%\plugins\dfsound" /I "%PR%\frontend" /I "%ROOT%\xbox" /I "%ROOT%\third_party\zlib" /I "%ROOT%\third_party\lightning\include" /I "%ROOT%\third_party\lightrec" /I "%ROOT%\third_party\lightrec\tlsf" /I "%ROOT%\third_party\xbox_shim"
set DEFS=-DNDEBUG -DPS1_DEBUG -DP_HAVE_MMAP=0 -DP_HAVE_POSIX_MEMALIGN=0 -DLIGHTREC -DLIGHTREC_STATIC -DLIGHTREC_CUSTOM_MAP=0 -DLIGHTREC_CODE_INV=1 -DLIGHTREC_ENABLE_THREADED_COMPILER=0 -DLIGHTREC_ENABLE_DISASSEMBLER=0 -DLIGHTREC_NO_DEBUG=1
REM -DPC_DX8 switches the shared glue (xtl.h -> windows.h) and the frontend (software
REM present path out, D3D9 device creation + message pump in).
set GPUDEFS=-DGPU_UNAI -DREARMED -DUSE_GPULIB=1 -DGPU_UNAI_NO_OLD -DPC_DX8
set FI=/FI "%ROOT%\third_party\lightning_compat\xbox_lightning_compat.h"
set CC=cl /nologo /c /arch:SSE /Zi /O2 /D_CRT_SECURE_NO_WARNINGS %DEFS% %FI% %INC% /Fo"%OUT%\\"

echo === lightning ===
for %%f in (lightning jit_memory jit_note jit_print jit_size jit_disasm) do %CC% /TC "%ROOT%\third_party\lightning\lib\%%f.c" || goto :err
echo === lightrec ===
for %%f in (blockcache constprop emitter interpreter lightrec memmanager optimizer regcache) do %CC% /TC "%ROOT%\third_party\lightrec\%%f.c" || goto :err
%CC% /TC "%ROOT%\third_party\lightrec\tlsf\tlsf.c" || goto :err
echo === pcsx core ===
for %%f in (gte gte_divider r3000a psxmem psxhw psxdma psxcounters psxevents mdec psxbios psxinterpreter misc cdrom sio decode_xa pad cdriso ppf) do %CC% /TC "%PR%\libpcsxcore\%%f.c" || goto :err
%CC% /TC "%PR%\libpcsxcore\lightrec\plugin.c" || goto :err
%CC% /TC "%PR%\libpcsxcore\new_dynarec\emu_if.c" || goto :err
echo === gpu (gpulib + DX8 glue renderer; NOT gpu_unai) ===
%CC% %GPUDEFS% /TC "%PR%\plugins\gpulib\gpu.c" || goto :err
%CC% %GPUDEFS% /TC "%PR%\plugins\gpulib\prim.c" || goto :err
%CC% %GPUDEFS% /TC "%ROOT%\xbox\xbox_gpu_dx8_glue.c" || goto :err
%CC% %GPUDEFS% /TP "%ROOT%\pc\pc_gpu_d3d9.cpp" || goto :err
echo === dfsound (software SPU) ===
for %%f in (spu dma freeze registers) do %CC% /TC "%PR%\plugins\dfsound\%%f.c" || goto :err
echo === zlib (inflate for compressed CD) ===
for %%f in (adler32 crc32 inffast inflate inftrees zutil) do %CC% /TC "%ROOT%\third_party\zlib\%%f.c" || goto :err
echo === portable glue (shared with Xbox) ===
for %%f in (pcsx_stubs lightrec_stubs) do %CC% /TC "%ROOT%\%%f.c" || goto :err
for %%f in (xbox_gpu_funcs xbox_gpu_glue xbox_cdra xbox_pgxp) do %CC% /TC "%ROOT%\xbox\%%f.c" || goto :err
REM xbox_spu_wire needs -DPC_DX8 so its platform-header guard picks windows.h (not xtl.h) for the SPU timer probe
%CC% -DPC_DX8 /TC "%ROOT%\xbox\xbox_spu_wire.c" || goto :err
echo === PC frontend + host glue + sound ===
%CC% %GPUDEFS% /TC "%ROOT%\pc\pc_frontend.c" || goto :err
%CC% /TC "%ROOT%\pc\pc_sound.c" || goto :err
%CC% /TC "%ROOT%\pc\pc_input.c" || goto :err
%CC% /TC "%ROOT%\pcsx_glue.c" || goto :err

echo === link ===
cl /nologo /Zi /Fe"%ROOT%\PS1emu_pc_dx8.exe" "%OUT%\*.obj" user32.lib gdi32.lib dsound.lib XInput9_1_0.lib d3d9.lib /link /SUBSYSTEM:CONSOLE || goto :err
echo BUILD OK: %ROOT%\PS1emu_pc_dx8.exe
exit /b 0
:err
echo BUILD FAILED
exit /b 1
