/*
 * oneos_audio_sink.c — Host-Safe AAudio PCM Mixer Sink for ErvinOS (charoite / MT6789)
 *
 * - Listens on /data/adb/oneos-mi/run/ipc/audio.sock (AF_UNIX SOCK_STREAM).
 * - Accepts 48 kHz 16-bit Stereo PCM from guest audio bridge and mixes cleanly into
 *   host HyperOS 3 audioserver via Android NDK libaaudio.so (AAUDIO_SHARING_MODE_SHARED).
 * - ZERO ALSA /dev/snd conflict — plays cleanly through speaker, headphones, BT, AudioRelay!
 * - Automatically closes AAudioStream on client disconnect or Standby detach.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <aaudio/AAudio.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;
static void handle_sig(int sig) { (void)sig; g_stop = 1; }

static AAudioStream *open_aaudio_output(void) {
    AAudioStreamBuilder *b = NULL;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK || !b) return NULL;
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSampleRate(b, 48000);
    AAudioStreamBuilder_setChannelCount(b, 2);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStream *s = NULL;
    if (AAudioStreamBuilder_openStream(b, &s) != AAUDIO_OK || !s) {
        AAudioStreamBuilder_delete(b);
        return NULL;
    }
    AAudioStreamBuilder_delete(b);
    if (AAudioStream_requestStart(s) != AAUDIO_OK) {
        AAudioStream_close(s);
        return NULL;
    }
    return s;
}

int main(int argc, char **argv) {
    const char *sock_path = "/data/adb/oneos-mi/run/ipc/audio.sock";
    bool dry_run = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) sock_path = argv[++i];
        else if (strcmp(argv[i], "--dry-run") == 0) dry_run = true;
    }

    signal(SIGTERM, handle_sig);
    signal(SIGINT, handle_sig);
    signal(SIGPIPE, SIG_IGN);

    AAudioStream *probe = open_aaudio_output();
    if (!probe) {
        fprintf(stderr, "AUDIO_SINK_ERR=open_failed\n");
        return 1;
    }
    int sr = AAudioStream_getSampleRate(probe);
    int ch = AAudioStream_getChannelCount(probe);
    AAudioStream_close(probe);

    printf("AUDIO_SINK_READY sr=%d ch=%d sock=%s dry_run=%d\n", sr, ch, sock_path, dry_run ? 1 : 0);
    fflush(stdout);
    if (dry_run) return 0;

    unlink(sock_path);
    int srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (srv < 0) return 2;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(srv, 4) != 0) {
        close(srv);
        return 3;
    }
    chmod(sock_path, 0666);

    int cli = -1;
    AAudioStream *stream = NULL;
    int16_t pcm[2048]; /* 1024 stereo frames = ~21ms */

    while (!g_stop) {
        if (cli < 0) {
            if (stream) { AAudioStream_close(stream); stream = NULL; }
            struct pollfd pfd = { srv, POLLIN, 0 };
            if (poll(&pfd, 1, 200) > 0 && (pfd.revents & POLLIN)) {
                cli = accept4(srv, NULL, NULL, SOCK_CLOEXEC);
            }
            continue;
        }
        struct pollfd pfd = { cli, POLLIN, 0 };
        int pr = poll(&pfd, 1, 200);
        if (pr <= 0) continue;
        if (pfd.revents & (POLLHUP | POLLERR)) {
            close(cli);
            cli = -1;
            continue;
        }
        ssize_t n = recv(cli, pcm, sizeof(pcm), 0);
        if (n <= 0) {
            close(cli);
            cli = -1;
            continue;
        }
        int32_t frames = (int32_t)(n / 4); /* 2 channels * 2 bytes */
        if (frames > 0) {
            if (!stream) stream = open_aaudio_output();
            if (stream) {
                (void)AAudioStream_write(stream, pcm, frames, 50000000LL);
            }
        }
    }

    if (stream) AAudioStream_close(stream);
    if (cli >= 0) close(cli);
    close(srv);
    unlink(sock_path);
    return 0;
}
