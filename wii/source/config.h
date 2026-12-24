// Settings, in three files in sd:/hi/private. Two of them are those of hi-proxy and
// hi-host, in the same form as on a computer.
#pragma once
#include "util.h"

enum { MAX_FORWARDS = 32, MAX_SITES = 16 };
typedef struct { int port; char domain[84]; bool paused; } Forward;
typedef struct {
	// hi-proxy.json
	char server[100], username[64], token[200], ui_key[40];
	int nforwards;
	Forward forwards[MAX_FORWARDS];
	// wii.json
	bool proxy_on, host_on, ftp_on, whole_card, reboot_weekly;
	int web_port, ftp_port, screen_minutes;
	char device[40], ntp[80];
	char password[200];  // salted hash
	char first_password[24]; // shown on the TV until somebody has logged in
	char dash_domain[84]; // the random name of the dashboard
	char dash_owner[64];  // the account it was claimed for, "" if not yet
	bool dash_public;
	bool zone_set;           // somebody chose it, or it was found out
} Config;
extern Config cfg;           // hold config_lock while using it
void config_lock(void);
void config_unlock(void);
void config_load(void);
typedef enum { SAVE_PROXY = 1, SAVE_WII = 2, SAVE_HOST = 4 } SaveWhat;
bool config_save(int what);  // call without the lock
uint32_t config_gen(void);   // changes whenever proxy settings are saved
bool password_ok(const char *password);
void password_set(const char *password); // call without the lock, then save
void random_name(char *out, size_t n);   // n letters and digits, a letter first

// from host.c
void host_load(Json *j);
void host_render(Buf *b);
