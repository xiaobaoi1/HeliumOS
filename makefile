# ====================================================================
# HeliumOS Makefile
# 默认: 生成 ISO 镜像 (便于快速启动)
# 可选: 生成 FAT32 硬盘镜像 (用于测试文件系统写入)
# 目录分层: kernel / user / third_party
# ====================================================================

# -------------------- 工具链 --------------------
ASM     = nasm
CC      = gcc
LD      = ld
QEMU    = qemu-system-i386
GRUB    = grub-mkrescue
LIBGCC  = $(shell $(CC) -m32 -print-libgcc-file-name)

# -------------------- 编译参数 --------------------
CFLAGS  = -m32 -ffreestanding -nostdlib -fno-pie -Wall -Wextra -g \
          -I kernel/include -MMD -MP                       # 公共头文件路径

# CFLAGS  = -m32 -ffreestanding -nostdlib -fno-pie -Wall -Wextra -g \
          -I kernel/include -DKERNEL_DEBUG -MMD -MP #DEBUG

ASMFLAGS = -f elf32
LDFLAGS = -m elf_i386 -T kernel/linker.ld -nostdlib

# -------------------- 目录结构 --------------------
BUILD_DIR   = build
BOOT_DIR    = kernel/boot
KERNEL_DIR  = kernel/core
DRIVERS_DIR = kernel/drivers
INCLUDE_DIR = kernel/include
MEMORY_DIR  = kernel/memory
PROCESS_DIR = kernel/process
FILESYS_DIR = kernel/fs
THIRD_PARTY = third_party

# -------------------- 目标文件列表 --------------------
OBJS = $(BUILD_DIR)/start.o \
       $(BUILD_DIR)/kmain.o \
       $(BUILD_DIR)/screen.o \
       $(BUILD_DIR)/serial.o \
	   $(BUILD_DIR)/tty.o \
	   $(BUILD_DIR)/pmm.o \
	   $(BUILD_DIR)/vmm.o \
	   $(BUILD_DIR)/heap.o \
	   $(BUILD_DIR)/gdt.o \
	   $(BUILD_DIR)/tss.o \
	   $(BUILD_DIR)/task.o \
	   $(BUILD_DIR)/proc.o \
	   $(BUILD_DIR)/signal.o \
	   $(BUILD_DIR)/printf.o \
	   $(BUILD_DIR)/string.o \
	   $(BUILD_DIR)/idt.o \
	   $(BUILD_DIR)/isr.o \
	   $(BUILD_DIR)/volume.o \
	   $(BUILD_DIR)/volmgr.o \
       $(BUILD_DIR)/path.o \
	   $(BUILD_DIR)/ata.o \
	   $(BUILD_DIR)/fat32.o \
	   $(BUILD_DIR)/elf_loader.o \
	   $(BUILD_DIR)/fs.o \
	   $(BUILD_DIR)/vfs.o \
	   $(BUILD_DIR)/syscall.o \
	   $(BUILD_DIR)/scheduler.o \
	   $(BUILD_DIR)/keyboard.o \
	   $(BUILD_DIR)/device.o \
	   $(BUILD_DIR)/blockdev.o \
	   $(BUILD_DIR)/devtree.o \
	   $(BUILD_DIR)/ipc.o \
	   $(BUILD_DIR)/token.o \
	   $(BUILD_DIR)/random.o \
	   $(BUILD_DIR)/pci.o \
	   $(BUILD_DIR)/partition.o \
	   $(BUILD_DIR)/uaccess.o \
	   $(BUILD_DIR)/rtc.o \
	   $(BUILD_DIR)/acpi.o \
	   $(BUILD_DIR)/panic.o \
	   $(BUILD_DIR)/irq.o \
	   $(BUILD_DIR)/uaccess_asm.o \
	   $(BUILD_DIR)/extable.o \
	   $(BUILD_DIR)/vma.o \
	   $(BUILD_DIR)/shm.o \
	   $(BUILD_DIR)/net.o \
	   $(BUILD_DIR)/rtl8139.o \
	   $(BUILD_DIR)/ac97.o \
	   $(BUILD_DIR)/e1000.o \
	   $(BUILD_DIR)/net_proto.o \
	   $(BUILD_DIR)/net_sock.o \
	   $(BUILD_DIR)/tcp.o \
	   $(BUILD_DIR)/kmap.o \
	   $(BUILD_DIR)/fb.o \
	   $(BUILD_DIR)/stdvga.o \
	   $(BUILD_DIR)/graphic.o \
	   $(BUILD_DIR)/virtio_gpu.o \
	   $(BUILD_DIR)/font.o \
	   $(BUILD_DIR)/display.o \
	   $(BUILD_DIR)/vga_text.o \
	   $(BUILD_DIR)/fb_char.o \
	   $(BUILD_DIR)/mouse.o \
	   $(BUILD_DIR)/input.o \
	   $(BUILD_DIR)/pty.o \
	   $(BUILD_DIR)/file_map.o \
	   $(BUILD_DIR)/ata_ahci.o \
	   $(BUILD_DIR)/ata_bmide.o \
	   $(BUILD_DIR)/ahci.o \


	   


# -------------------- 最终产物 --------------------
KERNEL_ELF = $(BUILD_DIR)/kernel.elf
ISO        = HeliumOS.iso
DISK_IMG   = $(BUILD_DIR)/HeliumOS.img

# ==================== 默认目标 ====================
all: $(DISK_IMG)




# ==================== 用户程序变量 ====================

USER_CFLAGS = -m32 -ffreestanding -fno-pic -fno-stack-protector \
              -Iuser/ -Iuser/libc/include -I$(THIRD_PARTY) \
              -I$(THIRD_PARTY)/bearssl/inc -MMD -MP

UFONT_OBJS = $(BUILD_DIR)/unicode_font.o $(BUILD_DIR)/ttf_font.o \
              $(BUILD_DIR)/libtext/font.o $(BUILD_DIR)/libtext/atlas.o \
              $(BUILD_DIR)/libdraw/draw.o $(BUILD_DIR)/libdraw/cmd.o \
              $(BUILD_DIR)/libdraw/backend.o

METHYLUI_DIR  = user/methylui
METHYLUI_OBJS = $(UFONT_OBJS) \
                $(BUILD_DIR)/methylui/mui_font.o \
                $(BUILD_DIR)/methylui/mui_surface.o \
                $(BUILD_DIR)/methylui/mui_clip.o \
                $(BUILD_DIR)/methylui/mui_widget.o \
                $(BUILD_DIR)/methylui/mui_context.o \
				$(BUILD_DIR)/methylui/mui_label.o \
                $(BUILD_DIR)/methylui/mui_textbox.o \
                $(BUILD_DIR)/methylui/mui_list.o \
                $(BUILD_DIR)/methylui/mui_scroll.o \
                $(BUILD_DIR)/methylui/mui_bmpload.o \
                $(BUILD_DIR)/methylui/mui_dialog.o \
                $(BUILD_DIR)/methylui/mui_draw.o \
                $(BUILD_DIR)/methylui/mui_controls.o \
                $(BUILD_DIR)/methylui/mui_panels.o


SEVENZ_NAMES := 7zAlloc 7zArcIn 7zBuf 7zBuf2 7zCrc 7zCrcOpt 7zDec 7zFile 7zStream \
                Bcj2 Bra Bra86 BraIA64 CpuArch Delta Lzma2Dec LzmaDec Ppmd7 Ppmd7Dec \
                LzmaEnc LzFind
SEVENZ_OBJS := $(addprefix $(BUILD_DIR)/7zip/,$(addsuffix .o,$(SEVENZ_NAMES)))

USER_APPS = init taskmgr shell idle test testkill sleeper argtest test_write \
            test_fault test_env count methylate cat echo head tail wc \
            test_mmap test_stack ping test_dns nc tcpserver \
            test_input test_pty wm term test_namedpipe test_perm \
			test_createwin test_ansi\
			dhcpclient desktop test_raw kilo test_malloc_loop \
			grep find hexdump test_mui_draw test_mui_button test_mui_form \
			test_dl test_libc test_malloc_big http about photos calc netsurf 7zgui \
            media logon authd devmgr drvprobe test_thread settings gallery copilot texttest \
            drawcmd_test

# SYS:/ 目录分组。构建镜像时按职责复制，而不是把所有程序摊在根目录。
SYSTEM_APPS = init idle shell wm desktop term logon authd dhcpclient taskmgr devmgr \
              settings gallery copilot
SYSTEM_TOOLS = cat echo head tail wc grep find hexdump count \
               ping nc tcpserver http
SYSTEM_APPS_SOFT = about photos calc netsurf 7zgui media kilo methylate
DRIVER_APPS = drvprobe
SYSTEM_TESTS = test testkill sleeper argtest test_write test_fault test_env \
               test_mmap test_stack test_dns test_input test_pty \
               test_namedpipe test_perm test_createwin test_ansi test_raw \
               test_malloc_loop test_mui_draw test_mui_button test_mui_form \
               test_dl test_libc test_malloc_big test_thread texttest drawcmd_test

# 需要 POSIX 兼容层的应用
PHOTO_PY ?= /mnt/d/Local/Python314/python.exe
PHOTO_SRCS := $(wildcard user/*.gif user/*.png user/*.jpg user/*.jpeg)

BEARSSL_SRCS := $(shell find $(THIRD_PARTY)/bearssl/src -name '*.c' 2>/dev/null)
BEARSSL_OBJS := $(patsubst $(THIRD_PARTY)/bearssl/src/%.c,$(BUILD_DIR)/bearssl/%.o,$(BEARSSL_SRCS))
BEARSSL_CFLAGS := -I$(THIRD_PARTY)/bearssl/inc -I$(THIRD_PARTY)/bearssl/src \
                  -DBR_USE_URANDOM=0 -DBR_USE_WIN32_RAND=0 \
                  -DBR_USE_UNIX_TIME=0 -DBR_USE_WIN32_TIME=0

USER_LIBS = libmath libmylib
USER_LIB_SOS = $(addprefix $(BUILD_DIR)/,$(addsuffix .so,$(USER_LIBS)))

USER_OBJS = $(addprefix $(BUILD_DIR)/,$(addsuffix .o,$(USER_APPS)))
USER_ELFS = $(addprefix $(BUILD_DIR)/,$(addsuffix .ELF,$(USER_APPS)))

LIBC_SRCS = $(basename $(notdir $(wildcard user/libc/*.c)))

LIBC_OBJS = $(addprefix $(BUILD_DIR)/libc_,$(addsuffix .o,$(LIBC_SRCS))) \
            $(BUILD_DIR)/libc_sigreturn.o \
            $(BUILD_DIR)/libc_setjmp.o


# ==================== 编译规则 ====================
$(BUILD_DIR)/start.o: $(BOOT_DIR)/start.asm
	@mkdir -p $(BUILD_DIR)
	$(ASM) $(ASMFLAGS) $< -o $@

$(BUILD_DIR)/%.o: $(KERNEL_DIR)/%.asm
	@mkdir -p $(BUILD_DIR)
	$(ASM) $(ASMFLAGS) $< -o $@

# 通用规则：编译 kernel/core/ 和 kernel/drivers/ 下的 .c 文件
$(BUILD_DIR)/%.o: $(KERNEL_DIR)/%.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/stdvga.o: $(KERNEL_DIR)/graphic/stdvga.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/graphic.o: $(KERNEL_DIR)/graphic/graphic.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: $(DRIVERS_DIR)/%.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: $(MEMORY_DIR)/%.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: $(PROCESS_DIR)/%.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: $(FILESYS_DIR)/%.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(KERNEL_ELF): $(OBJS)
	$(LD) $(LDFLAGS) $(OBJS) -o $@







# ==================== ISO 镜像（默认） ====================
$(ISO): $(KERNEL_ELF)
	@mkdir -p $(BUILD_DIR)/iso_root/boot/grub
	cp $(KERNEL_ELF) $(BUILD_DIR)/iso_root/boot/
	@echo "set timeout=5" > $(BUILD_DIR)/iso_root/boot/grub/grub.cfg
	@echo "menuentry \"HeliumOS\" {" >> $(BUILD_DIR)/iso_root/boot/grub/grub.cfg
	@echo "  multiboot2 /boot/kernel.elf" >> $(BUILD_DIR)/iso_root/boot/grub/grub.cfg
	@echo "}" >> $(BUILD_DIR)/iso_root/boot/grub/grub.cfg
	$(GRUB) -o $(ISO) $(BUILD_DIR)/iso_root > /dev/null 2>&1
	@echo "ISO 镜像生成成功: $(ISO)"

# ==================== 硬盘镜像（用于测试文件系统写入） ====================
$(DISK_IMG): $(KERNEL_ELF) $(USER_ELFS) $(USER_LIB_SOS) tcc-prepare $(BUILD_DIR)/TCC.ELF $(THIRD_PARTY)/fonts/msyh-16.hex $(THIRD_PARTY)/fonts/simhei.ttf user/models/SmolLM2-135M-Instruct-Q8_0.gguf user/models/copilot.kv
	@echo "正在创建 FAT32 硬盘镜像 (需要 sudo 权限)..."
	sudo umount /mnt/build 2>/dev/null || true
	sudo losetup -d /dev/loop22 2>/dev/null || true
	sudo losetup -d /dev/loop23 2>/dev/null || true
	dd if=/dev/zero of=$(DISK_IMG) bs=1M count=384 status=none
	(echo o; echo n; echo p; echo 1; echo 2048; echo; echo t; echo c; echo a; echo 1; echo w) | fdisk $(DISK_IMG) > /dev/null 2>&1
	@OFFSET=$$((2048*512)); \
	DISK_LOOP=$$(sudo losetup -f --show $(DISK_IMG)); \
	PART_LOOP=$$(sudo losetup -f --show -o $$OFFSET $(DISK_IMG)); \
	if [ -z "$$DISK_LOOP" ] || [ -z "$$PART_LOOP" ]; then \
	    echo "losetup -f 失败"; exit 1; \
	fi; \
	echo "loop 分配: disk=$$DISK_LOOP part=$$PART_LOOP"; \
	sudo mkfs.vfat -F 32 -n HELIUMOS $$PART_LOOP > /dev/null; \
	sudo mount $$PART_LOOP /mnt/build; \
	sudo mkdir -p /mnt/build/boot/grub /mnt/build/SYSTEM/BIN /mnt/build/SYSTEM/LIB \
	    /mnt/build/SYSTEM/FONTS /mnt/build/SYSTEM/CONFIG /mnt/build/SYSTEM/TOOLS \
	    /mnt/build/SYSTEM/TESTS /mnt/build/SYSTEM/DEV/INCLUDE /mnt/build/SYSTEM/DEV/LIB \
	    /mnt/build/SYSTEM/DEV/SRC /mnt/build/SYSTEM/DRIVERS /mnt/build/APPS /mnt/build/SHARE/ICONS \
	    /mnt/build/SHARE/EXAMPLES /mnt/build/USERS /mnt/build/TMP \
	    /mnt/build/SYSTEM/MODELS; \
	sudo cp $(KERNEL_ELF) /mnt/build/boot/; \
	sudo cp $(THIRD_PARTY)/fonts/unifont.hex /mnt/build/SYSTEM/FONTS/UNIFONT.HEX; \
	sudo cp $(THIRD_PARTY)/fonts/msyh-16.hex /mnt/build/SYSTEM/FONTS/UNIFONT-17.HEX; \
	sudo cp $(THIRD_PARTY)/fonts/simhei.ttf /mnt/build/SYSTEM/FONTS/DEFAULT.TTF; \
	for app in $(SYSTEM_APPS); do \
	    sudo cp $(BUILD_DIR)/$$app.ELF /mnt/build/SYSTEM/BIN/$$app; \
	done; \
	for app in $(SYSTEM_TOOLS); do \
	    sudo cp $(BUILD_DIR)/$$app.ELF /mnt/build/SYSTEM/TOOLS/$$app; \
	done; \
	for app in $(SYSTEM_APPS_SOFT); do \
	    sudo cp $(BUILD_DIR)/$$app.ELF /mnt/build/APPS/$$app; \
	done; \
	for app in $(SYSTEM_TESTS); do \
	    sudo cp $(BUILD_DIR)/$$app.ELF /mnt/build/SYSTEM/TESTS/$$app; \
	done; \
	for app in $(DRIVER_APPS); do \
	    sudo cp $(BUILD_DIR)/$$app.ELF /mnt/build/SYSTEM/DRIVERS/$$app.ELF; \
	done; \
	sudo cp user/drivers/DRIVER.INI /mnt/build/SYSTEM/DRIVERS/DRIVER.INI; \
	for lib in $(USER_LIBS); do \
	    sudo cp $(BUILD_DIR)/$$lib.so /mnt/build/SYSTEM/LIB/$$(echo $$lib | tr a-z A-Z).SO; \
	done; \
	sudo cp $(KERNEL_DIR)/kmain.c /mnt/build/SYSTEM/DEV/SRC/KMAIN.C; \
	sudo cp user/idle.c /mnt/build/SYSTEM/DEV/SRC/IDLE.C; \
	sudo cp user/kilo.c /mnt/build/SYSTEM/DEV/SRC/KILO.C; \
	sudo cp $(BUILD_DIR)/TCC.ELF /mnt/build/SYSTEM/DEV/TCC; \
	sudo cp -r $(BUILD_DIR)/tcc_sysroot/include/* /mnt/build/SYSTEM/DEV/INCLUDE/; \
	sudo cp -r $(BUILD_DIR)/tcc_sysroot/lib/* /mnt/build/SYSTEM/DEV/LIB/; \
	sudo cp user/folder.bmp /mnt/build/SHARE/ICONS/FOLDER.BMP; \
	sudo cp user/exec.bmp /mnt/build/SHARE/ICONS/EXEC.BMP; \
	sudo cp user/background.bmp /mnt/build/SHARE/BACKGROUND.BMP; \
	sudo cp user/example.jpg /mnt/build/SHARE/EXAMPLES/EXAMPLE.JPG; \
	sudo cp user/example.gif /mnt/build/SHARE/EXAMPLES/EXAMPLE.GIF; \
	sudo cp user/ime_dict.bin /mnt/build/SYSTEM/CONFIG/IME.DAT; \
	sudo cp user/models/SmolLM2-135M-Instruct-Q8_0.gguf /mnt/build/SYSTEM/MODELS/COPILOT.GGUF; \
	sudo cp user/models/copilot.kv /mnt/build/SYSTEM/MODELS/COPILOT.KV; \
	sudo sh -c 'echo "int main() { return 42; }" > /mnt/build/SYSTEM/TESTS/TEST.C'; \
	sudo sh -c 'printf "HELIUMOS\nLAYOUT=1\n" > /mnt/build/SYSTEM/VERSION'; \
	echo "set timeout=5" | sudo tee /mnt/build/boot/grub/grub.cfg > /dev/null; \
	echo "menuentry \"HeliumOS\" {" | sudo tee -a /mnt/build/boot/grub/grub.cfg > /dev/null; \
	echo "  multiboot2 /boot/kernel.elf" | sudo tee -a /mnt/build/boot/grub/grub.cfg > /dev/null; \
	echo "}" | sudo tee -a /mnt/build/boot/grub/grub.cfg > /dev/null; \
	sudo grub-install --target=i386-pc --boot-directory=/mnt/build/boot --modules="biosdisk part_msdos fat" $$DISK_LOOP > /dev/null 2>&1; \
	sync; \
	sudo umount /mnt/build; \
	sudo losetup -d $$PART_LOOP; \
	sudo losetup -d $$DISK_LOOP
	@echo "硬盘镜像生成成功: $(DISK_IMG)"

# 	test
# 	dd if=/dev/zero of=$(BUILD_DIR)/TESTIMG.img bs=1M count=64 status=none
# 	(echo o; echo n; echo p; echo 1; echo 2048; echo; echo t; echo c; echo w) | fdisk $(BUILD_DIR)/TESTIMG.img > /dev/null 2>&1
# 	@OFFSET=$$((2048*512)); \
# 	sudo losetup /dev/loop22 $(BUILD_DIR)/TESTIMG.img; \
# 	sudo losetup /dev/loop23 $(BUILD_DIR)/TESTIMG.img -o $$OFFSET; \

# 	sudo mkfs.vfat -F 32 /dev/loop23 > /dev/null; \
# 	sudo losetup -d /dev/loop23; \
# 	sudo losetup -d /dev/loop22
	

# ==================== 运行目标 ====================
# 默认运行 DISK（仅 ISO 没有硬盘，内核会 panic）
run: run-disk

# 旧式 ISO 启动入口，保留用于兼容
run-iso: $(ISO)
	$(QEMU) -cdrom $(ISO) -serial stdio -vga virtio

# 运行硬盘镜像（测试文件系统时使用）
run-disk: $(DISK_IMG)
	$(QEMU) -drive if=none,id=disk0,file=$(DISK_IMG),format=raw \
	        -device ide-hd,drive=disk0,bus=ide.0 \
	        -serial stdio -m 1024 \
	        -netdev user,id=n0 -device rtl8139,netdev=n0 \
	        -audiodev none,id=snd -device AC97,audiodev=snd \
	        -vga virtio \
	        -machine q35

run-tcp: $(DISK_IMG)
	$(QEMU) -drive file=$(DISK_IMG),format=raw -serial stdio -m 1024 \
	        -netdev user,id=n0,hostfwd=tcp::12345-:12345 \
	        -device rtl8139,netdev=n0 \
	        -audiodev none,id=snd -device AC97,audiodev=snd \
	        -vga virtio

# debug
debug-disk: $(DISK_IMG)
	$(QEMU) -drive file=$(DISK_IMG),format=raw -serial stdio -m 1024 \
	        -netdev user,id=n0 -device rtl8139,netdev=n0 \
	        -audiodev none,id=snd -device AC97,audiodev=snd \
	        -vga virtio -s -S
# ==================== 清理 ====================
clean:
	rm -rf $(BUILD_DIR) $(ISO) $(DISK_IMG)
	-$(MAKE) -C $(THIRD_PARTY)/tinycc clean >/dev/null 2>&1 || true

gdb: $(ISO)
	gdb-multiarch -ex "target remote localhost:1234" -ex "symbol-file build/kernel.elf" build/kernel.elf

pack:
	find . -type d \( -path ./third_party \) -prune \
  -o -type f \( -name "*.c" -o -name "*.h" -o -name "*.asm" -o -name "*.ld" -o -name "Makefile" \) -print0 \
  | xargs -0 -I {} sh -c 'echo "==================== {} ===================="; cat "{}"; echo ""' > project.txt

# ==================== 用户程序 ====================

# ---------- 编译 ----------

# $(BUILD_DIR)/crt0.o: user/crt0.asm
# 	@mkdir -p $(BUILD_DIR)
# 	$(ASM) $(ASMFLAGS) $< -o $@

$(BUILD_DIR)/crt0.o: user/crt0.S
	@mkdir -p $(BUILD_DIR)
	$(CC) -m32 -fno-asynchronous-unwind-tables -fno-unwind-tables -c $< -o $@

$(BUILD_DIR)/libc_sigreturn.o: user/libc/sigreturn.asm
	@mkdir -p $(BUILD_DIR)
	$(ASM) $(ASMFLAGS) $< -o $@

$(BUILD_DIR)/libc_setjmp.o: user/libc/setjmp.asm
	@mkdir -p $(BUILD_DIR)
	$(ASM) $(ASMFLAGS) $< -o $@

$(BUILD_DIR)/libc_%.o: user/libc/%.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD_DIR)/methylui/%.o: $(METHYLUI_DIR)/%.c
	@mkdir -p $(BUILD_DIR)/methylui
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD_DIR)/libtext/%.o: user/libtext/%.c
	@mkdir -p $(BUILD_DIR)/libtext
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD_DIR)/libdraw/%.o: user/libdraw/%.c
	@mkdir -p $(BUILD_DIR)/libdraw
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: user/%.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

# 内嵌拼音词库二进制（ChsPinyin.lex 反编译产物，12MB）
$(BUILD_DIR)/ime_dict_blob.o: user/ime_dict_blob.S user/ime_dict.bin
	@mkdir -p $(BUILD_DIR)
	$(CC) -m32 -c $< -o $@

# 基础库
# 每个库依赖的其他库（用 -l 指定）
EXTRA_LDLIBS_math :=
EXTRA_LDLIBS_mylib := -lmath

# 统一的 .so 编译规则
# $* 匹配的是 lib%.so 中的 %
$(BUILD_DIR)/lib%.so: user/lib/lib%.c
	@mkdir -p $(BUILD_DIR)
	$(CC) -m32 -ffreestanding -nostdlib -fno-stack-protector -shared -fPIC \
	      -Wl,--hash-style=sysv \
	      -Iuser/ -Iuser/libc/include -L$(BUILD_DIR) \
	      -o $@ $< $(EXTRA_LDLIBS_$*)

# libmylib 用 -lmath 链接，必须先产出 libmath.so；否则 -j 并行构建时
# 两者同时调度，链接 libmylib.so 会因找不到 -lmath 而失败（干净构建必现）。
$(BUILD_DIR)/libmylib.so: $(BUILD_DIR)/libmath.so

# ---------- 链接 ----------

EXTRA_OBJS_wm      := $(BUILD_DIR)/wm_font.o $(UFONT_OBJS)
EXTRA_OBJS_about   := $(METHYLUI_OBJS)
EXTRA_OBJS_photos  := $(BUILD_DIR)/image.o $(BUILD_DIR)/wm_font.o $(UFONT_OBJS)
EXTRA_OBJS_taskmgr := $(BUILD_DIR)/wm_font.o $(UFONT_OBJS)
EXTRA_OBJS_calc    := $(BUILD_DIR)/wm_font.o $(UFONT_OBJS) $(BUILD_DIR)/math_lib.o
EXTRA_OBJS_netsurf := $(BUILD_DIR)/wm_font.o $(UFONT_OBJS) $(BUILD_DIR)/bearssl/libbearssl.a
EXTRA_OBJS_desktop := $(BUILD_DIR)/wm_font.o $(METHYLUI_OBJS) $(BUILD_DIR)/ime_dict.o $(BUILD_DIR)/ime.o
EXTRA_OBJS_test_mui_draw := $(METHYLUI_OBJS)
EXTRA_OBJS_test_mui_button := $(METHYLUI_OBJS)
EXTRA_OBJS_test_mui_form := $(METHYLUI_OBJS)
EXTRA_OBJS_kilo :=
EXTRA_OBJS_methylate := $(METHYLUI_OBJS)
EXTRA_OBJS_settings := $(METHYLUI_OBJS)
EXTRA_OBJS_gallery := $(METHYLUI_OBJS)
EXTRA_OBJS_copilot := $(METHYLUI_OBJS)
EXTRA_OBJS_term      := $(UFONT_OBJS) $(BUILD_DIR)/ime_dict.o $(BUILD_DIR)/ime.o \
                        $(BUILD_DIR)/methylui/mui_font.o \
                        $(BUILD_DIR)/methylui/mui_surface.o \
                        $(BUILD_DIR)/methylui/mui_widget.o \
						$(BUILD_DIR)/methylui/mui_scroll.o \
                        $(BUILD_DIR)/methylui/mui_draw.o \
                        $(BUILD_DIR)/methylui/mui_textbox.o
EXTRA_OBJS_7zgui   := $(SEVENZ_OBJS) $(BUILD_DIR)/wm_font.o $(UFONT_OBJS)
EXTRA_OBJS_texttest := $(UFONT_OBJS)
EXTRA_OBJS_drawcmd_test := $(UFONT_OBJS)

# 统一链接规则（二次展开拿 EXTRA_OBJS_<stem>）
$(BUILD_DIR)/math_lib.o: user/lib/libmath.c user/libc/include/math.h
	@mkdir -p $(BUILD_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD_DIR)/bearssl/%.o: $(THIRD_PARTY)/bearssl/src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) $(BEARSSL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/bearssl/libbearssl.a: $(BEARSSL_OBJS)
	@mkdir -p $(BUILD_DIR)/bearssl
	ar rcs $@ $(BEARSSL_OBJS)

$(BUILD_DIR)/7zip/%.o: $(THIRD_PARTY)/7zip/C/%.c
	@mkdir -p $(BUILD_DIR)/7zip
	$(CC) $(USER_CFLAGS) -I$(THIRD_PARTY)/7zip/C -DUSE_FOPEN -DZ7_PPMD_SUPPORT -DZ7_EXTRACT_ONLY -DZ7_ST \
	      -include $(THIRD_PARTY)/7zip/helium_compat.h -c $< -o $@

.SECONDEXPANSION:
$(BUILD_DIR)/%.ELF: $(BUILD_DIR)/%.o $(BUILD_DIR)/crt0.o $(LIBC_OBJS) $$(EXTRA_OBJS_$$*) user/linker.ld
	$(LD) -m elf_i386 -T user/linker.ld -o $@ \
		$(BUILD_DIR)/crt0.o $< $(EXTRA_OBJS_$*) $(LIBC_OBJS)


# 打包静态库，供 TCC 使用
libc.a: $(LIBC_OBJS)
	ar rcs $(BUILD_DIR)/libc.a $(LIBC_OBJS)

tcc-build: libc.a $(BUILD_DIR)/crt0.o
	bash tools/build_tcc.sh

tcc-prepare: libc.a tcc-build
	@mkdir -p $(BUILD_DIR)/tcc_sysroot/include
	@mkdir -p $(BUILD_DIR)/tcc_sysroot/lib
	# 拷贝头文件
	cp -r user/libc/include/* $(BUILD_DIR)/tcc_sysroot/include/
	# 拷贝 crt0.o 和 libc.a
	cp $(BUILD_DIR)/crt0.o $(BUILD_DIR)/tcc_sysroot/lib/
	cp $(BUILD_DIR)/libc.a $(BUILD_DIR)/tcc_sysroot/lib/
	cp $(BUILD_DIR)/tcc/libtcc1.a $(BUILD_DIR)/tcc_sysroot/lib/


$(BUILD_DIR)/TCC.ELF: tcc-build
	@test -f $@ || { echo "TCC.ELF missing after tcc-build"; exit 1; }

tcc: $(BUILD_DIR)/TCC.ELF



dc:
	sudo umount /dev/loop23
	sudo losetup -d /dev/loop22
	sudo losetup -d /dev/loop23




# -------------------- 分层开发目标 --------------------
kernel: $(KERNEL_ELF)

user: $(BUILD_DIR)/shell.ELF $(BUILD_DIR)/desktop.ELF \
      $(BUILD_DIR)/wm.ELF $(BUILD_DIR)/term.ELF

third_party: $(BUILD_DIR)/bearssl/libbearssl.a $(SEVENZ_OBJS)

image: $(DISK_IMG)

# 声明伪目标
.PHONY: all kernel user third_party tcc-build image run run-iso run-disk debug debug-disk clean gdb pack run-net run-tcp $(DISK_IMG)
-include $(wildcard $(BUILD_DIR)/*.d) $(wildcard $(BUILD_DIR)/*/*.d) \
         $(wildcard $(BUILD_DIR)/*/*/*.d)
