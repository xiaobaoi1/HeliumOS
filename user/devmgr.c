#include "syscall.h"
#include "stdio.h"
#include "string.h"
#include "unistd.h"

#define DEV_EVENT_ADD    1
#define DEV_EVENT_REMOVE 2
#define DEV_EVENT_CHANGE 3
#define DEV_BUS_AHCI     2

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
        dprintf(2, "devmgr: driver manifest %s (size=%u)\n",
                ent.name, ent.size);
        n++;
    }
    fs_closedir(dir);
    dprintf(2, "devmgr: driver store entries=%d\n", n);
}

static const char *event_name(uint32_t type) {
    switch (type) {
        case DEV_EVENT_ADD: return "ADD";
        case DEV_EVENT_REMOVE: return "REMOVE";
        case DEV_EVENT_CHANGE: return "CHANGE";
        default: return "?";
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
            const char *bus = "?";
            if (ev.bus == DEV_BUS_AHCI) bus = "AHCI";
            else if (ev.bus == 0) bus = "PLATFORM";
            else if (ev.bus == 3) bus = "USB";
            dprintf(2, "devmgr: %s id=%u class=%u bus=%s name=%s\n",
                    event_name(ev.type), ev.id, ev.class_id, bus, ev.name);
            count++;
        }
        if (count > 0)
            dprintf(2, "devmgr: processed %d event(s)\n", count);

        sys_sleep_ms(500);
    }
    return 0;
}
