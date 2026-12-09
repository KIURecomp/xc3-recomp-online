#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    float pos[3], yaw;
    uint32_t sample_ms;
} MpPathSample;

// Ten points cover the jitter budget even at the fastest normal UDP cadence (4 ms).
typedef struct {
    MpPathSample path[10];
    unsigned count;
    float pos[3], yaw, offset_ms, jitter_ms;
    uint32_t baseline, clip, sample_ms, span_ms;
    uint64_t target_ns, received_ns, arrival_clock_ns;
} MpSmooth;

static inline uint16_t mp_motion_speed_pack(float speed) {
    if (!isfinite(speed) || speed <= 0.0f) return 0;
    return (uint16_t)fminf(speed * 20.0f + 0.5f, UINT16_MAX);
}

static inline float mp_motion_speed_unpack(uint16_t speed_q) {
    return speed_q * 0.05f;
}

static inline int mp_path_steady(const MpSmooth *s) {
    if (s->count < 3) return 0;
    const MpPathSample *b = &s->path[s->count - 1], *a = b - 1, *before = a - 1;
    float scale = (float)s->span_ms / (a->sample_ms - before->sample_ms);
    float error = 0, distance = 0;
    for (int index = 0; index < 3; index++) {
        float movement = b->pos[index] - a->pos[index];
        float change = movement - (a->pos[index] - before->pos[index]) * scale;
        error += change * change;
        distance += movement * movement;
    }
    return error <= distance * 0.0625f;
}

// Capture and arrival are on the receiver's monotonic clock. Until clock sync is ready, estimate capture from arrivals.
static inline void mp_smooth_step(MpSmooth *s, const float pos[3], float yaw, uint32_t clip, uint32_t baseline,
                                  uint32_t sample_ms, uint64_t capture_ns, uint64_t received_ns, uint64_t now_ns) {
    int32_t span = (int32_t)(sample_ms - s->sample_ms);
    int reset = !s->target_ns || baseline != s->baseline;
    if (reset || span > 0 || (!span && clip != s->clip)) {
        uint64_t elapsed_ns = span > 0 ? (uint64_t)span * 1000000 : 0;
        if (!reset) {
            const float *last = s->path[s->count - 1].pos;
            float x = pos[0] - last[0], y = pos[1] - last[1], z = pos[2] - last[2];
            reset = span > 350 || x * x + y * y + z * z > 64.0f || received_ns < s->received_ns || received_ns - s->received_ns > elapsed_ns + 250000000;
        }
        if (reset) {
            s->count = 0;
            s->jitter_ms = 0.0f;
            s->arrival_clock_ns = received_ns;
        }
        else {
            float interval_ms = (float)(received_ns - s->received_ns) * 1e-6f;
            s->jitter_ms += (fabsf(interval_ms - span) - s->jitter_ms) * 0.125f;
            uint64_t expected_ns = s->arrival_clock_ns + elapsed_ns;
            s->arrival_clock_ns = received_ns <= expected_ns ? received_ns : expected_ns + (received_ns - expected_ns) / 64;
            if (clip != s->clip) s->count = 0;
        }
        if (s->count == sizeof s->path / sizeof *s->path) {
            s->count--;
            memmove(s->path, s->path + 1, s->count * sizeof *s->path);
        }
        s->span_ms = s->count ? (uint32_t)span : 0;
        s->offset_ms = s->count ? s->offset_ms - span : 0.0f;
        s->path[s->count++] = (MpPathSample){{pos[0], pos[1], pos[2]}, yaw, sample_ms};
        s->baseline = baseline;
        s->clip = clip;
        s->sample_ms = sample_ms;
        s->received_ns = received_ns;
        if (capture_ns > received_ns) capture_ns = received_ns;
        s->target_ns = capture_ns ? capture_ns : s->arrival_clock_ns;
    }
    float age_ms = now_ns > s->target_ns ? (float)(now_ns - s->target_ns) * 1e-6f : 0.0f;
    if (s->count == 1) {
        memcpy(s->pos, s->path[0].pos, sizeof s->pos);
        s->yaw = s->path[0].yaw;
        // The clip can advance on its own clock before positional velocity is measurable.
        s->offset_ms = fminf(33.0f, age_ms);
        return;
    }

    float buffer_ms = fminf(33.0f, fmaxf(0.0f, 2.0f * (s->jitter_ms - 2.0f)));
    float lead_ms = fminf(33.0f, age_ms - buffer_ms);
    if (lead_ms > 2.0f * s->span_ms && !mp_path_steady(s)) lead_ms = 2.0f * s->span_ms;
    // Growing jitter must not rewind a path or a footstep we already presented.
    s->offset_ms = fmaxf(s->offset_ms, fmaxf(lead_ms, -(float)(s->sample_ms - s->path[0].sample_ms)));
    unsigned upper = s->count - 1;
    while (upper > 1 && s->offset_ms < -(float)(s->sample_ms - s->path[upper - 1].sample_ms)) upper--;
    const MpPathSample *a = &s->path[upper - 1], *b = &s->path[upper];
    float fraction = (s->offset_ms + (float)(s->sample_ms - b->sample_ms)) / (float)(b->sample_ms - a->sample_ms);
    float turn = remainderf(b->yaw - a->yaw, 6.28318531f);
    // A sharp pivot can leave the measured velocity pointing in the old direction.
    if (fraction > 0.0f && fabsf(turn) >= 1.57079633f) {
        fraction = 0;
        s->offset_ms = 0;
    }
    for (int index = 0; index < 3; index++) {
        s->pos[index] = b->pos[index] + (b->pos[index] - a->pos[index]) * fraction;
    }
    s->yaw = b->yaw + turn * fraction;
}
