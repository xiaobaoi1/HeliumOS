#include "syscall.h"
#include "stdio.h"
#include "string.h"
#include "unistd.h"

#define DEV_EVENT_ADD    1
#define DEV_EVENT_REMOVE 2
#define DEV_EVENT_CHANGE 3
#define DEV_BUS_AHCI     2

#define DRIVER_SPEC_MAX  8
#define DRIVER_PATH_MAX  160

struct driver_spec {
    char name[32];
    char path[DRIVER_PATH_MAX];
    int class_id;
    int bus;
    int used;
};

static struct driver_spec g_specs[DRIVER_SPEC_MAX];
static int g_spec_count;

static int ends_with_ini(const char *name) {
    int n = (int)strlen(name);
    if (n < 4) return 0;
    const char *p = name + n - 4;
    return p[0] == '.' &&
           (p[1] == 'I' || p[1] == 'i') &&
           (p[2] == 'N' || p[2] == 'n') &&
           (p[3] == 'I' || p[3] == 'i');
}

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    int n = (int)strlen(s);
    while (n > 0 && (s[n - 1] == '\r' || s[n - 1] == '\n' ||
                     s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = '\0';
    return s;
}

static int parse_int(const char *s) {
    int v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return v;
}

static struct driver_spec *alloc_spec(void) {
    if (g_spec_count >= DRIVER_SPEC_MAX) return NULL;
    struct driver_spec *sp = &g_specs[g_spec_count++];
    memset(sp, 0, sizeof(*sp));
    sp->class_id = -1;
    sp->bus = -1;
    sp->used = 1;
    return sp;
}

static void parse_manifest(const char *path) {
    int fd = fs_open(path, FS_O_RDONLY);
    if (fd < 0) return;
    struct driver_spec *sp = alloc_spec();
    if (!sp) { fs_close(fd); return; }

    char buf[512];
    int n = fs_read(fd, buf, sizeof(buf) - 1);
    fs_close(fd);
    if (n <= 0) return;
    buf[n] = '\0';

    char *line = buf;
    while (line && *line) {
        char *next = strchr(line, '\n');
        if (next) *next++ = '\0';
        char *s = trim(line);
        if (*s && *s != '#') {
            char *eq = strchr(s, '=');
            if (eq) {
                *eq = '\0';
                char *key = trim(s);
                char *val = trim(eq + 1);
                if (strcmp(key, "name") == 0)
                    strncpy(sp->name, val, sizeof(sp->name) - 1);
                else if (strcmp(key, "path") == 0)
                    strncpy(sp->path, val, sizeof(sp->path) - 1);
                else if (strcmp(key, "class") == 0)
                    sp->class_id = parse_int(val);
                else if (strcmp(key, "bus") == 0)
                    sp->bus = parse_int(val);
            }
        }
        line = next;
    }
    if (!sp->name[0] || !sp->path[0]) {
        sp->used = 0;
        return;
    }
    dprintf(2, "devmgr: manifest '%s' path=%s class=%d bus=%d\n",
            sp->name, sp->path, sp->class_id, sp->bus);
}

static void scan_driver_store(void) {
    int dir = fs_opendir("SYS:/SYSTEM/DRIVERS");
    if (dir < 0) {
        dprintf(2, "devmgr: no SYSTEM/DRIVERS directory (%d)\n", dir);
        return;
    }

    struct dirent ent;
    int n = 0;
    while (fs_readdir(dir, &ent) == 1) {
        if (ent.name[0] == '.') continue;
        char path[DRIVER_PATH_MAX];
        snprintf(path, sizeof(path), "SYS:/SYSTEM/DRIVERS/%s", ent.name);
        if (ends_with_ini(ent.name))
            parse_manifest(path);
        else
            dprintf(2, "devmgr: driver asset %s (size=%u)\n",
                    ent.name, ent.size);
        n++;
    }
    fs_closedir(dir);
    dprintf(2, "devmgr: driver store entries=%d specs=%d\n",
            n, g_spec_count);
}

static const char *event_name(uint32_t type) {
    switch (type) {
        case DEV_EVENT_ADD: return "ADD";
        case DEV_EVENT_REMOVE: return "REMOVE";
        case DEV_EVENT_CHANGE: return "CHANGE";
        default: return "?";
    }
}

static void launch_driver(struct driver_spec *sp, const struct dev_event *ev) {
    char path[DRIVER_PATH_MAX];
    if (strchr(sp->path, ':'))
        strncpy(path, sp->path, sizeof(path) - 1);
    else
        snprintf(path, sizeof(path), "SYS:/SYSTEM/DRIVERS/%s", sp->path);
    path[sizeof(path) - 1] = '\0';

    char id[16], cls[16], bus[16], bd[16];
    snprintf(id, sizeof(id), "%u", ev->id);
    snprintf(cls, sizeof(cls), "%u", ev->class_id);
    snprintf(bus, sizeof(bus), "%u", ev->bus);
    snprintf(bd, sizeof(bd), "%u", ev->blockdev_id);

    char *argv[] = {
        path, "--id", id, "--class", cls, "--bus", bus,
        "--block", bd, "--name", ev->name, NULL
    };
    struct spawn_params params;
    memset(&params, 0, sizeof(params));
    params.size = sizeof(params);
    params.in_fd = SPAWN_FD_INHERIT;
    params.out_fd = SPAWN_FD_INHERIT;
    params.err_fd = SPAWN_FD_INHERIT;
    params.in_pipe = params.out_pipe = params.err_pipe = -1;
    params.in_pty = params.out_pty = params.err_pty = -1;

    int h = proc_spawn(path, argv, &params);
    dprintf(2, "devmgr: launch %s for %s id=%u -> handle=%d\n",
            sp->name, ev->name, ev->id, h);
    if (h >= 0) proc_close(h);
}

static void handle_event(const struct dev_event *ev) {
    const char *bus = "?";
    if (ev->bus == DEV_BUS_AHCI) bus = "AHCI";
    else if (ev->bus == 0) bus = "PLATFORM";
    else if (ev->bus == 3) bus = "USB";

    dprintf(2, "devmgr: %s id=%u class=%u bus=%s bd=%u name=%s\n",
            event_name(ev->type), ev->id, ev->class_id, bus,
            ev->blockdev_id, ev->name);

    if (ev->type != DEV_EVENT_ADD) return;
    for (int i = 0; i < g_spec_count; i++) {
        struct driver_spec *sp = &g_specs[i];
        if (!sp->used) continue;
        if (sp->class_id >= 0 && sp->class_id != (int)ev->class_id) continue;
        if (sp->bus >= 0 && sp->bus != (int)ev->bus) continue;
        launch_driver(sp, ev);
    }
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;

    dprintf(2, "devmgr: starting\n");
    scan_driver_store();

    for (;;) {
        /* 由 DEVMGR 主动驱动热插拔扫描；IDLE 还会低频兜底。 */
        sys_dev_poll();

        struct dev_event ev;
        int count = 0;
        while (dev_event_poll(&ev) == 0) {
            handle_event(&ev);
            count++;
        }
        if (count > 0)
            dprintf(2, "devmgr: processed %d event(s)\n", count);

        sys_sleep_ms(500);
    }
    return 0;
}
