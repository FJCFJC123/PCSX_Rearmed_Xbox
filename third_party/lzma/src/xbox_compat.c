/*
 * xbox_compat.c - LZMA SDK shims for the RXDK/Xbox build.
 *
 * LzFind.c runtime-dispatches to SSE4.1/AVX2 match-finders via CPU_IsSupported_*
 * (normally in CpuArch.c). The Xbox CPU is a Pentium III (SSE1 only), so report
 * "not supported" and let LZMA use the generic C path. Avoids pulling CpuArch.c
 * (which references Win32 module APIs not present on the console).
 */
int CPU_IsSupported_SSE41(void) { return 0; }
int CPU_IsSupported_AVX2(void)  { return 0; }
