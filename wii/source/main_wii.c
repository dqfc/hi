#ifdef GEKKO
// The Wii: starts everything and shows the addresses and the log of visitors.
#include "app.h"
#include "config.h"
#include "fs.h"
#include "host.h"
#include "log.h"
#include "plat.h"
#include "plat_wii.h"
#include "tunnel.h"

#include <gccore.h>
#include <ogc/lwp_watchdog.h>
#include <stdarg.h>
#include <stdlib.h>
#include <unistd.h>
#include <wiiuse/wpad.h>

enum { MOST = 40 };
static int cols = 70, rows = 24; // of the console
static char shown[MOST][200], want[MOST][200];

static void row(int r, const char *color, const char *f, ...) PRINTF(3, 4);
static void row(int r, const char *color, const char *f, ...) {
	char t[160];
	va_list a;
	if (r >= rows) return;
	va_start(a, f);
	vsnprintf(t, sizeof t, f, a);
	va_end(a);
	for (char *c = t; *c; c++) if (*c < 32 || *c > 126) *c = '?'; // the font has no others
	t[cols] = 0;
	snprintf(want[r], sizeof want[r], "\x1b[%sm%-*s\x1b[0m", color, cols, t);
}
static void paint(void) {
	for (int r = 0; r < rows; r++) {
		if (!strcmp(shown[r], want[r])) continue;
		memcpy(shown[r], want[r], sizeof *shown);
		printf("\x1b[%d;1H%s", r + 1, want[r]);
	}
	fflush(stdout);
}

#define WHITE "37;1"
#define GREY "37"
#define BLUE "36;1"
#define YELLOW "33;1"
static bool can_link, code_shown;
static void draw(void) {
	Pool p = {0};
	char *status, *tlds, *code, *url, *problem;
	Json *results;
	proxy_status(&p, &status, &results, &tlds);
	proxy_link_state(&p, &code, &url, &problem);
	config_lock();
	Config *c = pool_alloc(&p, sizeof *c);
	*c = cfg;
	config_unlock();
	struct tm t;
	local_time(plat_time(), &t);
	uint64_t up = since(plat_ms(), app_since) / 60000;
	row(0, BLUE, "hi-wii %s    %02d:%02d    running for %u d %u h %u min", VERSION, t.tm_hour % 100, t.tm_min % 100, (unsigned)(up / 1440), (unsigned)(up / 60 % 24), (unsigned)(up % 60));
	char port[12] = "";
	if (c->web_port != 80) snprintf(port, sizeof port, ":%d", c->web_port);
	if (*lan_address) row(2, WHITE, "Dashboard   http://%s%s/", lan_address, port);
	else row(2, YELLOW, "Dashboard   connecting to the network ...");
	const Json *x = results;
	while (x && strcmp(x->key, c->dash_domain)) x = x->next;
	if (!c->dash_public || !c->proxy_on) row(3, GREY, " ");
	else if (!*c->token) row(3, GREY, "            hi://%s/ once this Wii is linked to a hi account", c->dash_domain);
	else if (x && !*x->str) row(3, WHITE, "            hi://%s/", c->dash_domain);
	else row(3, YELLOW, "            hi://%s/ (%s)", c->dash_domain, x ? x->str : status);
	port[0] = 0;
	if (c->ftp_port != 21) snprintf(port, sizeof port, ":%d", c->ftp_port);
	if (c->ftp_on && *lan_address) row(4, WHITE, "Files       ftp://%s%s/", lan_address, port); else row(4, GREY, "Files       FTP is off");
	if (*c->first_password) row(5, YELLOW, "Password    %s    (shown until somebody has logged in)", c->first_password); else row(5, GREY, " ");
	can_link = !*c->token && c->proxy_on && *lan_address, code_shown = code;
	if (code) row(6, YELLOW, "Link code   %s    enter it at %s", code, url);
	else if (can_link && proxy_link_asked()) row(6, YELLOW, "Link code   one moment ...");
	else if (can_link && *problem) row(6, YELLOW, "Link code   press A for a new one (%s)", problem);
	else if (can_link) row(6, WHITE, "Link code   press A to link this Wii to your hi account");
	else row(6, GREY, " ");
	row(7, GREY, " ");
	row(8, GREY, "--- visitors: %llu requests, %d now ---------------------------------------------------", (unsigned long long)server_requests, server_visitors());
	static char lines[MOST][96];
	int n = log_briefs(lines, rows - 11);
	for (int i = 0; i < rows - 11; i++) row(9 + i, i < n && strchr(lines[i], '*') == lines[i] + 9 ? BLUE : GREY, "%s", i < n ? lines[i] : " ");
	row(rows - 1, GREY, "%sHOME: exit    RESET: start again    POWER: turn off", code ? "B: cancel    " : "");
	pool_free(&p);
	paint();
}

static volatile bool reset_pressed, power_pressed;
static void on_reset(u32 irq, void *ctx) { (void)irq, (void)ctx; reset_pressed = true; }
static void on_power(void) { power_pressed = true; }
static void on_remote_power(s32 chan) { (void)chan; power_pressed = true; }

#ifdef HI_TEST
void *test_fb;
size_t test_fb_size;
#endif
static void *network(void *arg) { (void)arg; server_run(); return NULL; }

int main(int argc, char **argv) {
	plat_first(argc, argv);
	VIDEO_Init();
	PAD_Init();
	WPAD_Init();
	GXRModeObj *mode = VIDEO_GetPreferredMode(NULL);
	void *fb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(mode));
	VIDEO_ClearFrameBuffer(mode, fb, COLOR_BLACK);
	console_init(fb, 24, 32, mode->fbWidth - 48, mode->xfbHeight - 64, mode->fbWidth * VI_DISPLAY_PIX_SZ);
#ifdef HI_TEST
	test_fb = fb, test_fb_size = VIDEO_GetFrameBufferSize(mode);
#endif
	VIDEO_Configure(mode);
	VIDEO_SetNextFramebuffer(fb);
	CON_GetMetrics(&cols, &rows);
	cols = MIN(cols - 1, 150), rows = MIN(rows - 1, MOST); // a full last line would scroll
	VIDEO_SetBlack(false);
	VIDEO_Flush();
	VIDEO_WaitVSync();
	printf("\x1b[2J\x1b[2;0HOne moment ...\n");

	SYS_SetResetCallback(on_reset);
	SYS_SetPowerCallback(on_power);
	WPAD_SetPowerButtonCallback(on_remote_power);
	WPAD_SetIdleTimeout(120);

	if (!plat_start()) {
		printf("\nThere is no SD card or USB drive with a FAT file system. HOME: exit\n");
		for (;;) {
			WPAD_ScanPads(), PAD_ScanPads();
			if (WPAD_ButtonsDown(0) & (WPAD_BUTTON_HOME | WPAD_CLASSIC_BUTTON_HOME) || PAD_ButtonsDown(0) & PAD_BUTTON_START || reset_pressed) exit(0);
			if (power_pressed) SYS_ResetSystem(SYS_POWEROFF, 0, 0);
			VIDEO_WaitVSync();
		}
	}
	app_init();
	if (*plat_before) log_event("%s", plat_before);
	if (!plat_can_restart()) log_event("boot.dol is not where this was started from, so a crash ends the program");
	LWP_SetThreadPriority(LWP_GetSelf(), 45);
	app_start();
	thread_start(network, NULL, 128 << 10, PRIO_NET);

	printf("\x1b[2J");
	uint64_t used = plat_ms(), drawn = 0;
	bool dark = false;
	while (!plat_leaving()) {
		uint32_t any = 0;
		bool home = false, a = false, b = false;
		WPAD_ScanPads(), PAD_ScanPads();
		for (int i = 0; i < 4; i++) {
			uint32_t w = WPAD_ButtonsDown(i), g = PAD_ButtonsDown(i);
			any |= w | g;
			a |= (w & (WPAD_BUTTON_A | WPAD_CLASSIC_BUTTON_A)) || (g & PAD_BUTTON_A);
			b |= (w & (WPAD_BUTTON_B | WPAD_CLASSIC_BUTTON_B)) || (g & PAD_BUTTON_B);
			home |= (w & (WPAD_BUTTON_HOME | WPAD_CLASSIC_BUTTON_HOME)) || (g & PAD_BUTTON_START);
		}
		uint64_t now = plat_ms();
		if (power_pressed) app_stop("turned off"), plat_off();
		else if (reset_pressed) app_stop("RESET was pressed"), reset_pressed = false, app_restart_soon(false);
		else if (home && !dark) app_stop("left with HOME"), plat_exit();
		else if (!dark && a && can_link && !code_shown) proxy_link_ask(), drawn = 0;
		else if (!dark && b && code_shown) proxy_link_cancel(), drawn = 0;
		if (any || code_shown) used = now; // the code should stay readable
		int minutes = cfg.screen_minutes;
		bool off = minutes && since(now, used) > (uint64_t)minutes * 60000;
		if (off != dark) VIDEO_SetBlack(dark = off), VIDEO_Flush();
		if (!dark && now >= drawn + 500) draw(), drawn = now;
#ifdef HI_TEST
		static uint64_t told;
		if (now > told + 5000) told = now, SYS_Report("TEST up %u s, memory %u, stack %u, sockets %d, files %d\n", (unsigned)(now / 1000), (unsigned)plat_memory_free(), (unsigned)plat_stack_left(), net_open(), fs_open_count());
#endif
		plat_sleep(20);
	}
	printf("\x1b[2J\x1b[2;0HOne moment ...\n");
	VIDEO_SetBlack(false), VIDEO_Flush();
	plat_leave();
}
#endif
