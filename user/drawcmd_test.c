/* drawcmd_test —— 阶段 4 验证：窗口内容全部由绘制命令产生。
 *
 * 这个窗口不写任何像素，只往共享内存里的命令列表追加 fill/text，
 * 由 WM 在自己的合成缓冲里执行。用来验证：
 *   - wm_request.flags = WM_FLAG_CMD 的窗口能被正常创建/合成
 *   - 命令坐标是客户区坐标，WM 负责加窗口偏移
 *   - 与半透明/拖动等既有合成路径共存（WM 对 CMD 窗口强制走完整重绘）
 */
#include "syscall.h"
#include "stdio.h"
#include "string.h"
#include <stdint.h>
#include "wm_proto.h"
#include "shm_layout.h"
#include "libdraw/cmd.h"

#define CW 420
#define CH 220

int main(void) {
    int inbox = -1;
    for (int i = 0; i < 2000; i++) {
        inbox = pipe_open(WM_INBOX_NAME, 1);
        if (inbox >= 0) break;
        sys_sleep_ms(5);
    }
    if (inbox < 0) {
        printf("drawcmd_test: wm inbox not ready\n");
        return 1;
    }

    char shm_name[16], ev_name[16];
    snprintf(shm_name, sizeof(shm_name), "dcmd-%d", proc_getpid());
    snprintf(ev_name, sizeof(ev_name), "dcmd-ev-%d", proc_getpid());

    int size = (int)shm_total_size_cmd(CW, CH);
    int shm_id = sys_shm_open(shm_name, (uint32_t)size, 0);
    if (shm_id < 0) { printf("drawcmd_test: shm open failed\n"); return 1; }

    unsigned int addr = sys_mmap(0, (uint32_t)size, PROT_READ | PROT_WRITE,
                                 MAP_SHARED, shm_id, 0);
    if ((int)addr <= 0) { printf("drawcmd_test: mmap failed\n"); return 1; }

    struct shm_hdr *hdr = (struct shm_hdr *)addr;
    memset(hdr, 0, SHM_HDR_SIZE);
    hdr->cur_x0 = SHM_DIRTY_EMPTY;
    hdr->pub_x0 = SHM_DIRTY_EMPTY;

    struct draw_cmd_list *cmds =
        (struct draw_cmd_list *)shm_cmd_area((void *)addr, CW, CH);
    draw_cmd_init(cmds);

    pipe_unlink(ev_name);
    int fds[2];
    if (pipe_named(ev_name, fds) < 0) { printf("drawcmd_test: pipe failed\n"); return 1; }
    int ev = fds[0];
    pipe_close(fds[1]);

    struct wm_request req;
    memset(&req, 0, sizeof(req));
    req.magic = WM_MAGIC;
    req.type = WM_REQ_CREATE;
    req.kind = WM_KIND_NORMAL;
    req.x = 160;
    req.y = 120;
    req.w = CW;
    req.h = CH;
    req.min_w = CW;
    req.min_h = CH;
    req.max_w = CW;
    req.max_h = CH;
    req.owner_pid = (uint32_t)proc_getpid();
    req.flags = WM_FLAG_CMD;
    strncpy(req.shm_name, shm_name, sizeof(req.shm_name) - 1);
    strncpy(req.ev_name, ev_name, sizeof(req.ev_name) - 1);
    strncpy(req.title, "CMD mode", sizeof(req.title) - 1);
    if (pipe_write(inbox, &req, sizeof(req)) != (int)sizeof(req)) {
        printf("drawcmd_test: create request failed\n");
        return 1;
    }

    int tick = 0;
    for (;;) {
        struct wm_event e;
        while (pipe_avail(ev) >= (int)sizeof(e)) {
            if (pipe_read(ev, &e, sizeof(e)) != (int)sizeof(e)) break;
            if (e.type == WM_EV_CLOSE || e.type == WM_EV_CLOSE_REQUEST) {
                printf("drawcmd_test: closed\n");
                return 0;
            }
        }

        /* 每帧重新组包：填充 + 文字，坐标都是客户区坐标 */
        draw_cmd_reset(cmds);
        draw_cmd_fill(cmds, 0, 0, CW, CH, 0xFF1E1E22);
        draw_cmd_fill(cmds, 12, 12, CW - 24, 40, 0xFF2D6CDF);
        draw_cmd_text(cmds, 22, 24, "CMD mode rendering", 0xFFFFFFFF, 0);
        draw_cmd_text(cmds, 22, 64, "No pixel writes in this window", 0xFFB0B0B0, 0);
        draw_cmd_fill(cmds, 20, 96, 180, 52, 0xFF3AA55A);
        draw_cmd_text(cmds, 32, 112, "fill + text", 0xFFFFFFFF, 0);
        draw_cmd_fill(cmds, 220, 96, 40, 52, (tick & 32) ? 0xFFE0A030 : 0xFF604020);
        draw_cmd_text(cmds, 20, 170, "WM executes these commands", 0xFF808080, 0);
        draw_cmd_submit(cmds);

        /* 通知 WM：整窗重绘 */
        hdr->pub_x0 = 0;
        hdr->pub_y0 = 0;
        hdr->pub_x1 = CW;
        hdr->pub_y1 = CH;
        hdr->counter++;

        tick++;
        sys_sleep_ms(40);
    }
}
