/* The unified layout test again with the fault guard: recompiled loads and
 * stores through bad guest pointers must be caught, mapped and reported. */
#define UNIFIED_MAP
#define GUARD_TEST
#define XBOX_GUARD_FILE "faults.txt"
#include "../../xbox/xbox_guard.c"
#include "retag_test.c"