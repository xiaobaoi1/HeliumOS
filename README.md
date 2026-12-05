# Dependence
```bash
sudo apt update
sudo apt install -y \
    build-essential nasm gcc-multilib \
    grub-pc-bin grub-common \
    xorriso mtools \
    qemu-system-x86 \
    gdb-multiarch
```

# Documentation

- [技术实现手册](docs/manual_26_11_11.md)：内核/用户态链路、数据结构、已知问题清单
- [目录结构说明](docs/layout.md)：`kernel/`、`user/`、`third_party/` 分层
- [系统盘布局](docs/sys_layout.md)：`SYS:/` 的 SYSTEM/APPS/USERS/SHARE 分层
- [设备模型](docs/device_model.md)：blockdev、devtree、AHCI hotplug 当前边界
- [权限系统规范](docs/permissions.md)：UID/GID、VFS、token、权限 syscall 与 POSIX/Linux 边界
- [TODO](TODO.md)：架构演进和 backlog

## Desktop features

- Place a BMP file beside an item with the suffix `.bmp` (for example,
  `SYS:/APPS/APP.ELF.bmp`) to customize its desktop and file-manager icon.
- Hover over a taskbar window button to preview it; right-click the button or
  preview to close the window.
- Use `MEDIA <file.wav>` for PCM WAV playback (48 kHz, mono/stereo, 8/16-bit)
  on supported AC'97 hardware. The desktop volume control adjusts playback.
- Right-click a file and choose the 7-Zip action to open an archive or start
  compressing a selected file; ZIP/7z archives can also be opened directly.
- On the first boot, create a local account in the login terminal. The
  credentials are stored as a salted password verifier in
  `SYS:/SYSTEM/CONFIG/USER.DAT`;
  subsequent boots require a password.
