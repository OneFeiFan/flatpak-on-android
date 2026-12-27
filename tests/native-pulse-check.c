/* This probe discards samples as they arrive. It never writes or logs PCM. */
#include <pulse/simple.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <math.h>

static pa_simple *stream(pa_stream_direction_t dir, const char *device)
{
    const pa_sample_spec fmt = {PA_SAMPLE_S16LE, 48000, 1};
    pa_buffer_attr attrs = {(uint32_t)-1, 9600, (uint32_t)-1, (uint32_t)-1, 1920};
    int err;
    pa_simple *s = pa_simple_new(NULL, "NativeAudioCheck", dir, device, "Test", &fmt, NULL, &attrs, &err);
    if (!s) {
        fprintf(stderr, "pulse stream error %d\n", err);
        exit(2);
    }
    return s;
}
int main(int argc, char **argv)
{
    if (getuid() < 10000 || access("/.flatpak-info", R_OK))
        return 1;
    alarm(18);
    int err;
    int16_t samples[960];
    if (argc == 2 && !strcmp(argv[1], "--mic")) {
        pa_simple *rec = stream(PA_STREAM_RECORD, NULL);
        int active = 0;
        for (int n = 0; n < 50; n++) {
            if (pa_simple_read(rec, samples, sizeof samples, &err) < 0)
                return 3;
            int energy = 0;
            for (int i = 0; i < 960; i++)
                energy += abs(samples[i]);
            active += energy > 0;
        }
        pa_simple_free(rec);
        printf("microphone rate=48000 frames=48000 non_silent_chunks=%d/50 uid=%d\n", active, getuid());
        return active == 0 ? 4 : 0;
    }
    pa_simple *monitor = stream(PA_STREAM_RECORD, "flatpak_output.monitor");
    pa_simple *play = stream(PA_STREAM_PLAYBACK, NULL);
    for (int i = 0; i < 960; i++)
        samples[i] = (int16_t)(180 * sin(i * 2 * 3.141592653589793 * 500 / 48000));
    for (int n = 0; n < 12; n++)
        if (pa_simple_write(play, samples, sizeof samples, &err) < 0)
            return 5;
    if (pa_simple_drain(play, &err) < 0)
        return 6;
    int found = 0;
    for (int n = 0; n < 60 && !found; n++) {
        if (pa_simple_read(monitor, samples, sizeof samples, &err) < 0)
            return 7;
        double c = 0, s = 0;
        for (int i = 0; i < 960; i++) {
            double a = i * 2 * 3.141592653589793 * 500 / 48000;
            c += samples[i] * cos(a);
            s += samples[i] * sin(a);
        }
        found = hypot(c, s) > 960;
    }
    pa_simple_free(play);
    pa_simple_free(monitor);
    printf("pulse_sink_monitor_500Hz=%s uid=%d\n", found ? "pass" : "fail", getuid());
    return found ? 0 : 8;
}
