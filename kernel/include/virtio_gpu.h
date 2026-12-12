#ifndef VIRTIO_GPU_H
#define VIRTIO_GPU_H

#include <stdint.h>

/* virtio-gpu (legacy virtio-pci) 2D 显示驱动。
 * 初始化成功后接管 fb_info，WM 直接渲染到 GPU 资源后备内存，
 * 并通过 virtio_gpu_flush_rect() 提交 TRANSFER_TO_HOST_2D + RESOURCE_FLUSH。
 * 返回值：0 成功；<0 未找到/初始化失败（回退 VBE 帧缓冲）。 */
int  virtio_gpu_init(void);
int  virtio_gpu_active(void);
void virtio_gpu_flush_rect(int x0, int y0, int x1, int y1);
/* 批量提交脏矩形：rects 为 n 组 {x0,y0,x1,y1}。
 * 每个矩形单独 TRANSFER，最后对并集做一次 RESOURCE_FLUSH。 */
void virtio_gpu_flush_rects(const int *rects, int n);

#endif
