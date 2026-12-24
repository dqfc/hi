// What starts everything and keeps it healthy.
#pragma once
#include "util.h"

#define VERSION "1.0"

void app_init(void);               // reads the settings; the card must be there
void app_start(void);              // starts all threads but the network's, which is server_run
void app_restart_soon(bool reboot); // a second from now, so that the answer still gets out
void app_stop(const char *why);    // finishes writing, for turning off and restarting
extern uint64_t card_free, card_total; // 0 while unknown
extern uint64_t app_since;         // when the program started

// ftp.c
void ftp_start(void);
int ftp_sessions(void);
