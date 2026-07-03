@echo off
REM Native Windows (x86) debug build of the PS1 core + DX8-style HARDWARE renderer
REM via Direct3D 9. This is the PC twin of the Xbox DX8 build: it runs the SAME
REM renderer glue (xbox\xbox_gpu_dx8_glue.c) as the console, only the device backend
REM differs (pc\pc_gpu_d3d9.cpp here vs xbox\xbox_gpu_dx8.cpp on the NV2A). Lets us
REM debug the HW render path on PC with a real debugger + PIX/RenderDoc, free of the
REM software renderer (build_pc.bat) and free of NV2A hardware quirks.
REM 32-bit because the lightrec/lightning JIT backend targets x86-32.
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars32.bat" >nul

REM ROOT derives from this script's own folder so the build works in any worktree.
set ROOT=%~dp0
if "%ROOT:~-1%"=="\" set ROOT=%ROOT:~0,-1%
set PR=%ROOT%\third_party\pcsx_rearmed
set OUT=%TEMP%\pcobj_dx8
if not exist "%OUT%" mkdir "%OUT%"
del /q "%OUT%\*.obj" >nul 2>&1

set INC=/I "%PR%\libpcsxcore" /I "%PR%\libpcsxcore\new_dynarec" /I "%PR%\include" /I "%PR%" /I "%PR%\plugins\gpulib" /I "%PR%\plugins\gpu_unai" /I "%PR%\plugins\dfsound" /I "%PR%\frontend" /I "%ROOT%\xbox" /I "%ROOT%\third_party\zlib" /I "%ROOT%\third_party\lightning\include" /I "%ROOT%\third_party\lightrec" /I "%ROOT%\third_party\lightrec\tlsf" /I "%ROOT%\third_party\xbox_shim"
REM LIGHTREC_CUSTOM_MAP=1 on PC: run the JIT from the Xbox-style fast-mem RAM mirror
REM (pc/pc_xbox_mem.c provides xbox_fastmem_*; pcsx_stubs.c's custom-map path uses it).
set DEFS=-DNDEBUG -DPS1_DEBUG -DP_HAVE_MMAP=0 -DP_HAVE_POSIX_MEMALIGN=0 -DLIGHTREC -DLIGHTREC_STATIC -DLIGHTREC_CUSTOM_MAP=1 -DLIGHTREC_CODE_INV=1 -DLIGHTREC_ENABLE_THREADED_COMPILER=0 -DLIGHTREC_ENABLE_DISASSEMBLER=0 -DLIGHTREC_NO_DEBUG=1
REM -DPC_DX8 switches the shared glue (xtl.h -> windows.h) and the frontend (software
REM present path out, D3D9 device creation + message pump in).
set GPUDEFS=-DGPU_UNAI -DREARMED -DUSE_GPULIB=1 -DGPU_UNAI_NO_OLD -DPC_DX8
set FI=/FI "%ROOT%\third_party\lightning_compat\xbox_lightning_compat.h"
REM CHD support: libchdr + LZMA SDK + zstd shim (zlib already in %INC%).
set CHDINC=/I "%ROOT%\third_party\libchdr\include" /I "%ROOT%\third_party\lzma\include" /I "%ROOT%\third_party\zstd_shim"
set CC=cl /nologo /c /arch:SSE /Zi /O2 /D_CRT_SECURE_NO_WARNINGS %DEFS% %FI% %INC% /Fo"%OUT%\\"

echo === lightning ===
for %%f in (lightning jit_memory jit_note jit_print jit_size jit_disasm) do %CC% /TC "%ROOT%\third_party\lightning\lib\%%f.c" || goto :err
echo === lightrec ===
for %%f in (blockcache constprop emitter interpreter lightrec memmanager optimizer regcache) do %CC% /TC "%ROOT%\third_party\lightrec\%%f.c" || goto :err
%CC% /TC "%ROOT%\third_party\lightrec\tlsf\tlsf.c" || goto :err
echo === pcsx core ===
for %%f in (gte gte_divider r3000a psxmem psxhw psxdma psxcounters psxevents mdec psxbios psxinterpreter misc cdrom sio decode_xa pad ppf) do %CC% /TC "%PR%\libpcsxcore\%%f.c" || goto :err
REM cdriso built separately with HAVE_CHD so it reads .chd via libchdr (xbox_chd_open_win32)
%CC% -DHAVE_CHD %CHDINC% /TC "%PR%\libpcsxcore\cdriso.c" || goto :err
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
echo === chd (libchdr + LZMA + zstd shim) ===
for %%f in (LzmaDec LzmaEnc LzFind Alloc xbox_compat) do %CC% -D_7ZIP_ST -DZ7_ST -DZ7_NO_LARGE_PAGES %CHDINC% /TC "%ROOT%\third_party\lzma\src\%%f.c" || goto :err
%CC% %CHDINC% /TC "%ROOT%\third_party\zstd_shim\zstd_shim.c" || goto :err
for %%f in (libchdr_bitstream libchdr_huffman libchdr_cdrom libchdr_flac libchdr_chd) do %CC% %CHDINC% /TC "%ROOT%\third_party\libchdr\src\%%f.c" || goto :err
%CC% -DPC_DX8 %CHDINC% /TC "%ROOT%\xbox\xbox_chd.c" || goto :err
echo === portable glue (shared with Xbox) ===
for %%f in (pcsx_stubs lightrec_stubs) do %CC% /TC "%ROOT%\%%f.c" || goto :err
for %%f in (xbox_gpu_funcs xbox_gpu_glue xbox_cdra xbox_spu_wire xbox_pgxp) do %CC% /TC "%ROOT%\xbox\%%f.c" || goto :err
echo === PC frontend + host glue + sound ===
%CC% %GPUDEFS% /TC "%ROOT%\pc\pc_frontend.c" || goto :err
%CC% /TC "%ROOT%\pc\pc_sound.c" || goto :err
%CC% /TC "%ROOT%\pc\pc_input.c" || goto :err
%CC% /TC "%ROOT%\pc\pc_xbox_mem.c" || goto :err
%CC% /TC "%ROOT%\pcsx_glue.c" || goto :err

echo === link ===
cl /nologo /Zi /Fe"%ROOT%\PS1emu_pc_dx8.exe" "%OUT%\*.obj" user32.lib gdi32.lib dsound.lib XInput9_1_0.lib d3d9.lib /link /SUBSYSTEM:CONSOLE || goto :err
echo BUILD OK: %ROOT%\PS1emu_pc_dx8.exe
exit /b 0
:err
echo BUILD FAILED
exit /b 1
