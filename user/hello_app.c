/* hello_app.c - P20 example application shipped in hello.umpkg
 *
 * It is a normal ring3 ELF program: the kernel loads it from
 * /apps/hello/HELLO.ELF (dynamic load from VFS, not the embedded demo
 * binary) and redirects its stdout to the package console window plus the
 * serial log.  Reading /apps/hello/README.TXT proves that package resources
 * were installed next to the executable.
 */
#include "ulib.h"

static void out(const char *s)
{
    u64 n = strlen(s);
    if (n) write(1, s, n);
}

int main(void)
{
    char buf[128];
    out("hello-pkg: started from .umpkg (dynamic ELF load)\n");

    int fd = open("/apps/hello/README.TXT", 0);
    if (fd >= 0) {
        int n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n > 0) {
            buf[n] = 0;
            out("hello-pkg: resource README.TXT: ");
            out(buf);
        } else {
            out("hello-pkg: resource read failed\n");
        }
    } else {
        out("hello-pkg: resource open failed\n");
    }

    out("hello-pkg: done\n");
    return 0;
}
