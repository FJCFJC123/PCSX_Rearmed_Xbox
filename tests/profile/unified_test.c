/* The retag and mapped access checks again, with the console's unified
 * memory layout: one offset for RAM, the scratchpad and the BIOS. */
#define UNIFIED_MAP
#include "retag_test.c"
