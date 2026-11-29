#include "syscall.h"
#include "stdio.h"
#include "stdlib.h"
#include "errno.h"

#define WAV_FILE_LIMIT (4u * 1024u * 1024u)

static int report_audio_error(int status) {
    switch (status) {
        case 0:
            return 0;
        case EIO:
            fprintf(stderr, "media: audio DMA failed\n");
            break;
        case ENOMEM:
            fprintf(stderr, "media: not enough DMA memory\n");
            break;
        case EFAULT:
            fprintf(stderr, "media: invalid WAV buffer\n");
            break;
        case EINVAL:
            fprintf(stderr, "media: unsupported or malformed PCM WAV\n");
            break;
        case EBUSY:
            fprintf(stderr, "media: audio device is busy\n");
            break;
        case ERANGE:
            fprintf(stderr, "media: WAV exceeds supported playback size\n");
            break;
        case ETIMEDOUT:
            fprintf(stderr, "media: audio DMA timed out\n");
            break;
        case ENODEV:
            fprintf(stderr, "media: no supported AC97 audio device\n");
            break;
        default:
            fprintf(stderr, "media: audio playback failed (%d)\n", status);
            break;
    }
    return 1;
}

int main(int argc, char **argv) {
    struct fstat_buf st;
    unsigned char *wav;
    unsigned int loaded = 0;
    int fd;

    if (argc != 2) {
        fprintf(stderr, "usage: media <file.wav>\n");
        return 2;
    }

    fd = fs_open(argv[1], FS_O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "media: cannot open %s (%d)\n", argv[1], fd);
        return 1;
    }
    if (fs_fstat(fd, &st) < 0 || st.size < 12 ||
        st.size > WAV_FILE_LIMIT) {
        fprintf(stderr, "media: invalid or oversized WAV file\n");
        fs_close(fd);
        return 1;
    }

    wav = (unsigned char*)malloc(st.size);
    if (!wav) {
        fprintf(stderr, "media: not enough memory to load WAV file\n");
        fs_close(fd);
        return 1;
    }

    while (loaded < st.size) {
        int n = fs_read(fd, wav + loaded, st.size - loaded);
        if (n <= 0) {
            fprintf(stderr, "media: WAV read failed (%d)\n", n);
            free(wav);
            fs_close(fd);
            return 1;
        }
        loaded += (unsigned int)n;
    }
    fs_close(fd);

    {
        int status = audio_play_wav(wav, loaded);
        free(wav);
        return report_audio_error(status);
    }
}
