/* pkg.h - P20 minimal application packages (.umpkg) */
#ifndef PKG_H
#define PKG_H

#include "types.h"

#define PKG_NAME_MAX    24
#define PKG_TITLE_MAX   40
#define PKG_VER_MAX     20
#define PKG_FILE_MAX    24
#define PKG_DEPS_MAX    32

/* One installed application, parsed from /apps/<name>/APP.MANIFEST. */
typedef struct {
    char name[PKG_NAME_MAX];
    char title[PKG_TITLE_MAX];
    char version[PKG_VER_MAX];
    char exec[PKG_FILE_MAX];
    char icon[PKG_FILE_MAX];
    char deps[PKG_DEPS_MAX];
    u32  bytes;
    u32  files;
} pkg_app_t;

/* shell integration */
void pkg_shell(const char *args);          /* pkg install/remove/list/run */
int  pkg_install(const char *path);
int  pkg_remove(const char *name);
void pkg_list(void);

/* dynamic start-menu registry (reads /apps manifests every time) */
int  pkg_app_count(void);
int  pkg_app_at(int index, pkg_app_t *out);
int  pkg_icon_load(const pkg_app_t *app, u32 *pixels, int max_pixels);
void pkg_log_apps(void);

/* launch / console */
int  pkg_run(const char *name);
int  pkg_console_active(void);
void pkg_console_feed(const void *data, u32 len);

void pkg_init(void);
const char *pkg_last_error(void);

#endif
