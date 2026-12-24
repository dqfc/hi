#pragma once
#include "util.h"
void plat_first(int argc, char **argv); // before everything else
bool plat_start(void);                  // false if there is no card
void plat_start_random(void);           // once the private folder is there
void plat_stir(const void *d, size_t n);
size_t plat_stack_left(void);
bool plat_can_restart(void);
extern char plat_before[260];
// Leaving is asked for by any thread, and done by the main one with plat_leave.
void plat_exit(void);
void plat_off(void);
bool plat_leaving(void);
void plat_leave(void) __attribute__((noreturn));
