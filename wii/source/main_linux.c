// Only for testing on a computer: main_linux FOLDER
#include "app.h"
#include "config.h"
#include "fs.h"
#include "host.h"
#include "log.h"
#include "plat.h"
#include "tunnel.h"
#ifndef GEKKO
#include <signal.h>
#include <stdlib.h>
#include <string.h>
extern bool test_hosts;
int main(int argc, char **argv) {
	if (argc < 2) return 2;
	signal(SIGPIPE, SIG_IGN);
	setvbuf(stdout, NULL, _IOLBF, 0);
	test_hosts = getenv("HI_TEST_HOSTS") != NULL;
	snprintf(base_path, sizeof base_path, "%s", argv[1]);
	if (getenv("HI_TEST_CARD")) { // the folder above is the card, as sd: is on the Wii
		static char card[256];
		snprintf(card, sizeof card, "%s", argv[1]);
		*strrchr(card, '/') = 0;
		card_root = card, fold_names = true;
	}
	app_init(), app_start();
	server_run();
}
#endif
