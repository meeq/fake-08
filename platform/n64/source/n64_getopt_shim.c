// libdragon's toolchain declares getopt() (getopt.h) but doesn't implement
// it. source/main.cpp -- shared across all FAKE-08 platforms -- calls it to
// parse -w/-h window-size flags. N64's entrypoint always calls main(0, NULL)
// (see libdragon's src/entrypoint.S), so there's never anything to parse;
// this stub just needs to satisfy the linker and immediately report "no more
// options".
#include <stddef.h>
#include <getopt.h>

char *optarg = NULL;
int optind = 1;
int opterr = 1;
int optopt = 0;

int getopt(int argc, char *const argv[], const char *optstring) {
    (void)argc;
    (void)argv;
    (void)optstring;
    return -1;
}
