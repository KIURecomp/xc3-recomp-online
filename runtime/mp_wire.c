// TCP framing and multiplayer message bodies (mp.h).
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "mp.h"

int mp_send(PlatSock s, int type, const void *body, size_t n) {
    if (n >= MP_MSG_MAX || (n && !body)) return 0;
    uint8_t frame[n + 5];
    uint32_t len = (uint32_t)n + 1;
    uint8_t head[5] = {(uint8_t)len, (uint8_t)(len >> 8), (uint8_t)(len >> 16), (uint8_t)(len >> 24), (uint8_t)type};
    memcpy(frame, head, sizeof head);
    if (n) memcpy(frame + sizeof head, body, n);
    return plat_tcp_send(s, frame, sizeof frame);
}

static int recv_all(PlatSock s, uint8_t *p, size_t n) {
    while (n) {
        long k = plat_tcp_recv(s, p, n);
        if (k <= 0) return 0;
        p += k, n -= (size_t)k;
    }
    return 1;
}

int mp_recv(PlatSock s, uint8_t **buf, size_t *cap, size_t *n) {
    uint8_t head[5];
    if (!recv_all(s, head, 5)) return -1;
    uint32_t len = (uint32_t)head[0] | (uint32_t)head[1] << 8 | (uint32_t)head[2] << 16 | (uint32_t)head[3] << 24;
    if (len < 1 || len > MP_MSG_MAX) return -1;
    *n = len - 1;
    if (*n > *cap) {
        uint8_t *b = realloc(*buf, *n);
        if (!b) return -1;
        *buf = b, *cap = *n;
    }
    return *n && !recv_all(s, *buf, *n) ? -1 : head[4];
}

void mp_put_u8(MpOut *o, int v) {
    if (o->n < sizeof o->b) o->b[o->n++] = (uint8_t)v;
    else o->bad = 1;
}

void mp_put_str(MpOut *o, const char *s) {
    size_t n = strnlen(s, MP_NAME - 1);
    if (o->n + 1 + n > sizeof o->b) {
        o->bad = 1;
        return;
    }
    o->b[o->n++] = (uint8_t)n;
    memcpy(o->b + o->n, s, n);
    o->n += n;
}

int mp_get_u8(MpIn *in) {
    if (in->p < in->end) return *in->p++;
    in->bad = 1;
    return 0;
}

int mp_get_i8(MpIn *in) { return (int8_t)mp_get_u8(in); }

void mp_get_str(MpIn *in, char out[MP_NAME]) {
    size_t n = (size_t)mp_get_u8(in);
    out[0] = 0;
    if (in->bad || n >= MP_NAME || n > (size_t)(in->end - in->p) || memchr(in->p, 0, n)) {
        in->bad = 1;
        return;
    }
    memcpy(out, in->p, n);
    out[n] = 0;
    in->p += n;
}

int mp_get_done(const MpIn *in) { return !in->bad && in->p == in->end; }

void mp_copy_str(char *dst, size_t cap, const char *src) {
    size_t n = strnlen(src, cap - 1);
    if (src[n])
        while (n && ((unsigned char)src[n] & 0xc0) == 0x80) n--;
    memcpy(dst, src, n);
    dst[n] = 0;
}

void mp_put_u32(MpOut *o, uint32_t v) {
    for (int i = 0; i < 4; i++) mp_put_u8(o, (int)(v >> 8 * i));
}

static void put_u16(MpOut *o, uint16_t v) { mp_put_u8(o, v & 0xff), mp_put_u8(o, v >> 8); }

static uint16_t get_u16(MpIn *in) {
    int low = mp_get_u8(in);
    return (uint16_t)(low | mp_get_u8(in) << 8);
}

uint32_t mp_get_u32(MpIn *in) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= (uint32_t)mp_get_u8(in) << 8 * i;
    return v;
}

static void put_f32(MpOut *o, float f) {
    uint32_t v;
    memcpy(&v, &f, 4);
    mp_put_u32(o, v);
}

static float get_f32(MpIn *in) {
    uint32_t v = mp_get_u32(in);
    float f;
    memcpy(&f, &v, 4);
    return isfinite(f) && f > -1e7f && f < 1e7f ? f : (in->bad = 1, 0);   // no NaN, Inf or far-off values from a peer
}

void mp_loot_put(MpOut *out, int type, const MpLoot *drop) {
    mp_put_u32(out, drop->key);
    if (type != MP_LOOT_GONE) mp_put_u32(out, drop->count);
    if (type == MP_LOOT_TAKE) {
        put_u16(out, drop->item);
        mp_put_u8(out, drop->flags & 1);
    }
    if (type != MP_LOOT_SPAWN) return;
    mp_put_u32(out, drop->map);
    put_u16(out, drop->item);
    put_u16(out, drop->appearance);
    mp_put_u8(out, drop->flags);
    for (int i = 0; i < 3; i++) put_f32(out, drop->pos[i]);
    for (int i = 0; i < 11; i++) put_f32(out, drop->launch[i]);
}

int mp_loot_get(MpLoot *drop, int type, MpIn *in) {
    *drop = (MpLoot){.key = mp_get_u32(in)};
    if (type != MP_LOOT_GONE) drop->count = mp_get_u32(in);
    if (type == MP_LOOT_TAKE) {
        drop->item = get_u16(in);
        drop->flags = (uint8_t)mp_get_u8(in);
        if (drop->flags > 1) return 0;
    }
    if (type != MP_LOOT_SPAWN) return drop->key && (type == MP_LOOT_GONE || drop->count) && !in->bad;
    drop->map = mp_get_u32(in);
    drop->item = get_u16(in);
    drop->appearance = get_u16(in);
    drop->flags = (uint8_t)mp_get_u8(in);
    for (int i = 0; i < 3; i++) drop->pos[i] = get_f32(in);
    for (int i = 0; i < 11; i++) drop->launch[i] = get_f32(in);
    return drop->map && drop->item && drop->count && ((drop->flags & 1) || drop->count == 1) && !in->bad;
}

void mp_encounter_put(MpOut *o, const MpEncounter *event) {
    mp_put_u32(o, event->map);
    mp_put_u32(o, event->id);
    if (event->kind == MP_REMATCH) {
        put_u16(o, (uint16_t)event->level);
    }
    else {
        mp_put_u8(o, event->nth);
        for (int index = 0; index < 3; index++) put_f32(o, event->home[index]);
    }
}

int mp_encounter_get(MpEncounter *event, int kind, MpIn *in) {
    event->kind = kind;
    event->map = mp_get_u32(in);
    event->id = mp_get_u32(in);
    if (kind == MP_REMATCH) {
        event->level = (int16_t)get_u16(in);
        if (event->level < -1 || event->level > 255) return 0;
    }
    else if (kind == MP_DEFEAT) {
        event->nth = (uint8_t)mp_get_u8(in);
        for (int index = 0; index < 3; index++) event->home[index] = get_f32(in);
    }
    else return 0;
    return event->map && event->id && mp_get_done(in);
}

static int tutorial_payload_size(uint16_t type) {
    // XC3's battle adapter reports combat, hit feedback, resolved Art hit, and Art use respectively.
    static const uint8_t sizes[] = {0, 1, 5, 6};
    return type >= 10000 && type <= 10003 ? sizes[type - 10000] : -1;
}

void mp_tutorial_action_put(MpOut *out, const MpTutorialAction *action) {
    int size = tutorial_payload_size(action->type);
    if (size < 0) { out->bad = 1; return; }
    mp_put_u32(out, action->map);
    mp_put_u32(out, action->enemy);
    put_u16(out, action->tutorial);
    put_u16(out, action->step);
    put_u16(out, action->story);
    put_u16(out, action->type);
    mp_put_u8(out, action->slot);
    mp_put_u8(out, action->nth);
    for (int i = 0; i < 3; i++) put_f32(out, action->home[i]);
    for (int i = 0; i < size; i++) mp_put_u8(out, action->payload[i]);
}

int mp_tutorial_action_get(MpTutorialAction *action, MpIn *in) {
    action->map = mp_get_u32(in);
    action->enemy = mp_get_u32(in);
    action->tutorial = get_u16(in);
    action->step = get_u16(in);
    action->story = get_u16(in);
    action->type = get_u16(in);
    action->slot = (uint8_t)mp_get_u8(in);
    action->nth = (uint8_t)mp_get_u8(in);
    for (int i = 0; i < 3; i++) action->home[i] = get_f32(in);
    int size = tutorial_payload_size(action->type);
    memset(action->payload, 0, sizeof action->payload);
    for (int i = 0; i < size; i++) action->payload[i] = (uint8_t)mp_get_u8(in);
    if (action->type == 10001 && action->payload[0] > 1) return 0;
    if (action->type == 10002 && (action->payload[2] > 1 || action->payload[3] > 1 || action->payload[4] > 1)) return 0;
    return size >= 0 && action->map && action->enemy && action->tutorial && action->slot < MP_CHARS && mp_get_done(in);
}

void mp_tutorial_step_put(MpOut *out, const MpTutorialStep *passed) {
    put_u16(out, passed->tutorial);
    put_u16(out, passed->step);
}

int mp_tutorial_step_get(MpTutorialStep *passed, MpIn *in) {
    passed->tutorial = get_u16(in);
    passed->step = get_u16(in);
    return passed->tutorial && mp_get_done(in);
}

void mp_quests_put(MpOut *out, const MpQuests *quests) {
    uint16_t n = quests->n > MP_QUESTS_MAX ? MP_QUESTS_MAX : quests->n;
    put_u16(out, n);
    for (int i = 0; i < (n + 7) / 8; i++) mp_put_u8(out, quests->done[i]);
    uint8_t active = quests->active_n > MP_QUESTS_ACTIVE ? MP_QUESTS_ACTIVE : quests->active_n;
    mp_put_u8(out, active);
    for (int i = 0; i < active; i++) {
        put_u16(out, quests->active[i].quest);
        put_u16(out, quests->active[i].purpose);
        mp_put_u8(out, quests->active[i].ready);
    }
    uint8_t lessons = quests->lessons_n > MP_LESSON_FLAG_BYTES ? MP_LESSON_FLAG_BYTES : quests->lessons_n;
    mp_put_u8(out, lessons);
    for (int i = 0; i < lessons; i++) mp_put_u8(out, quests->lessons[i]);
    uint8_t doors = quests->doors_n > MP_DOOR_FLAG_BYTES ? MP_DOOR_FLAG_BYTES : quests->doors_n;
    mp_put_u8(out, doors);
    for (int i = 0; i < doors; i++) mp_put_u8(out, quests->doors[i]);
}

int mp_quests_get(MpQuests *quests, MpIn *in) {
    quests->n = get_u16(in);
    if (quests->n > MP_QUESTS_MAX) return 0;
    memset(quests->done, 0, sizeof quests->done);
    for (int i = 0; i < (quests->n + 7) / 8; i++) quests->done[i] = (uint8_t)mp_get_u8(in);
    quests->active_n = (uint8_t)mp_get_u8(in);
    if (quests->active_n > MP_QUESTS_ACTIVE) return 0;
    memset(quests->active, 0, sizeof quests->active);
    for (int i = 0; i < quests->active_n; i++) {
        quests->active[i].quest = get_u16(in);
        quests->active[i].purpose = get_u16(in);
        quests->active[i].ready = (uint8_t)mp_get_u8(in);
    }
    quests->lessons_n = (uint8_t)mp_get_u8(in);
    if (quests->lessons_n > MP_LESSON_FLAG_BYTES) return 0;
    memset(quests->lessons, 0, sizeof quests->lessons);
    for (int i = 0; i < quests->lessons_n; i++) quests->lessons[i] = (uint8_t)mp_get_u8(in);
    quests->doors_n = (uint8_t)mp_get_u8(in);
    if (quests->doors_n > MP_DOOR_FLAG_BYTES) return 0;
    memset(quests->doors, 0, sizeof quests->doors);
    for (int i = 0; i < quests->doors_n; i++) quests->doors[i] = (uint8_t)mp_get_u8(in);
    return mp_get_done(in);
}

void mp_info_put(MpOut *out, const MpInfo *info) {
    uint16_t n = info->n > MP_INFO_ITEMS ? MP_INFO_ITEMS : info->n, m = info->m > MP_INFO_TOPICS ? MP_INFO_TOPICS : info->m;
    put_u16(out, n);
    for (int i = 0; i < (n + 7) / 8; i++) mp_put_u8(out, info->owned[i]);
    put_u16(out, m);
    for (int i = 0; i < (m + 7) / 8; i++) mp_put_u8(out, info->held[i]);
}

int mp_info_get(MpInfo *info, MpIn *in) {
    memset(info->owned, 0, sizeof info->owned);
    memset(info->held, 0, sizeof info->held);
    info->n = get_u16(in);
    if (info->n > MP_INFO_ITEMS) return 0;
    for (int i = 0; i < (info->n + 7) / 8; i++) info->owned[i] = (uint8_t)mp_get_u8(in);
    info->m = get_u16(in);
    if (info->m > MP_INFO_TOPICS) return 0;
    for (int i = 0; i < (info->m + 7) / 8; i++) info->held[i] = (uint8_t)mp_get_u8(in);
    // Bits past n and m in the last byte are not the sender's: they stay clear.
    if (info->n % 8) info->owned[info->n / 8] &= (uint8_t)((1u << (info->n % 8)) - 1);
    if (info->m % 8) info->held[info->m / 8] &= (uint8_t)((1u << (info->m % 8)) - 1);
    return mp_get_done(in);
}

static void status_put(MpOut *o, const MpEffect *s) {
    uint8_t app = s->applier < MP_CHARS ? s->applier : 0x0fu;
    uint8_t meta = app | (s->param1 ? 0x10u : 0u) | (s->param2 ? 0x20u : 0u);
    mp_put_u8(o, s->row), mp_put_u8(o, meta);
    put_u16(o, s->rem_q), put_u16(o, s->init_q), mp_put_u32(o, s->param0);
    if (meta & 0x10u) mp_put_u32(o, s->param1);
    if (meta & 0x20u) mp_put_u32(o, s->param2);
}

static int status_get(MpEffect *s, MpIn *in) {
    *s = (MpEffect){0};
    s->row = (uint8_t)mp_get_u8(in);
    uint8_t meta = (uint8_t)mp_get_u8(in);
    uint8_t app = meta & 0x0fu;
    s->applier = app < MP_CHARS ? app : 0xffu;
    s->rem_q = get_u16(in), s->init_q = get_u16(in), s->param0 = mp_get_u32(in);
    if (meta & 0x10u) s->param1 = mp_get_u32(in);
    if (meta & 0x20u) s->param2 = mp_get_u32(in);
    return !in->bad && s->row >= 1 && s->row <= MP_STATUS_ROW_MAX && (app < MP_CHARS || app == 0x0fu);
}

static int status_list_get(MpEffect *effects, int count, int capacity, MpIn *in) {
    if (count > capacity) return 0;
    uint64_t rows = 0;
    for (int index = 0; index < count; index++) {
        if (!status_get(&effects[index], in)) return 0;
        uint64_t bit = 1ull << effects[index].row;
        if (rows & bit) return 0;
        rows |= bit;
    }
    return 1;
}

void mp_pose_put(MpOut *o, const MpPose *p) {
    if (p->foes_n > MP_FOES || p->mates_n > MP_CHARS || p->grants_n > MP_GRANTS) {
        o->bad = 1;
        return;
    }
    int has_healed = p->grants_n != 0;
    for (int i = 0; i < MP_CHARS; i++)
        has_healed |= p->healed[i] != 0 || p->revive_seq[i] != 0 || p->cleanse_seq[i] != 0;
    int has_chain = (p->flags & MP_POSE_CHAIN) != 0 || p->round != 0 || p->chain_phase != 0;
    int has_event = p->event[0] != 0;
    uint8_t wflags = (uint8_t)(p->flags & ~(MP_POSE_HAS_HEALED | MP_POSE_HAS_CHAIN | MP_POSE_HAS_EVENT));
    if (has_healed) wflags |= MP_POSE_HAS_HEALED;
    if (has_chain) wflags |= MP_POSE_HAS_CHAIN;
    if (has_event) wflags |= MP_POSE_HAS_EVENT;

    mp_put_u32(o, p->map);
    for (int i = 0; i < 3; i++) put_f32(o, p->pos[i]);
    put_f32(o, p->yaw);
    mp_put_u8(o, p->chr), mp_put_u8(o, wflags);
    put_u16(o, p->clock), mp_put_u8(o, p->weather), put_u16(o, p->region[0]), put_u16(o, p->region[1]);
    mp_put_u32(o, p->mot_hash), put_u16(o, p->mot_time_q), put_u16(o, p->move_speed_q);

    mp_put_u8(o, p->foes_n);
    for (int i = 0; i < p->foes_n; i++) {
        const MpFoe *f = &p->foes[i];
        if (f->st_n > MP_NATIVE_STATUS_SLOTS) { o->bad = 1; return; }
        mp_put_u32(o, f->type);
        for (int k = 0; k < 3; k++) put_f32(o, f->home[k]);
        for (int k = 0; k < 3; k++) put_f32(o, f->pos[k]);
        put_f32(o, f->yaw);
        mp_put_u32(o, f->hp), mp_put_u32(o, f->max_hp), mp_put_u32(o, f->dealt), mp_put_u32(o, f->shield_dealt);
        uint8_t fflags = (uint8_t)((f->elite & 1) | ((f->enraged & 1) << 1));
        mp_put_u8(o, f->runs), mp_put_u8(o, f->nth), mp_put_u8(o, f->level), mp_put_u8(o, fflags);
        mp_put_u8(o, f->react), mp_put_u8(o, f->react_seq), mp_put_u8(o, f->react_ev), mp_put_u8(o, f->react_kb),
            mp_put_u8(o, f->react_applier);
        put_u16(o, f->react_rem_q), put_u16(o, f->react_max_q), put_u16(o, f->calm_q);
        mp_put_u8(o, f->dispel_seq), mp_put_u8(o, f->wake_seq);
        mp_put_u32(o, f->mot_hash), put_u16(o, f->mot_time_q), put_u16(o, f->move_speed_q);
        mp_put_u8(o, f->action.seq), mp_put_u8(o, f->action.kind), mp_put_u8(o, f->action.slot), mp_put_u8(o, f->action.target),
            mp_put_u8(o, f->aggro_target);
        uint8_t amask = 0;
        for (int s = 0; s < MP_CHARS; s++)
            if (f->aggro[s]) amask |= (uint8_t)(1u << s);
        mp_put_u8(o, amask);
        for (int s = 0; s < MP_CHARS; s++)
            if (amask & (1u << s)) mp_put_u32(o, f->aggro[s]);
        mp_put_u8(o, f->st_n);
        for (int s = 0; s < f->st_n; s++) status_put(o, &f->st[s]);
    }
    mp_put_u8(o, p->mates_n);
    for (int i = 0; i < p->mates_n; i++) {
        const MpMate *m = &p->mates[i];
        if (m->st_n > MP_STATUS_MAX) { o->bad = 1; return; }
        mp_put_u8(o, m->slot);
        for (int k = 0; k < 3; k++) put_f32(o, m->pos[k]);
        put_f32(o, m->yaw), mp_put_u32(o, m->hp), mp_put_u32(o, m->max_hp);
        mp_put_u32(o, m->mot_hash), put_u16(o, m->mot_time_q), put_u16(o, m->move_speed_q), mp_put_u8(o, m->mot_flags);
        mp_put_u8(o, m->action.seq), mp_put_u8(o, m->action.kind), mp_put_u8(o, m->action.slot), mp_put_u8(o, m->action.fusion),
            mp_put_u8(o, m->action.target);
        mp_put_u8(o, m->st_n);
        for (int s = 0; s < m->st_n; s++) status_put(o, &m->st[s]);
    }
    if (has_healed) {
        for (int i = 0; i < MP_CHARS; i++) mp_put_u32(o, p->healed[i]);
        for (int i = 0; i < MP_CHARS; i++) {
            mp_put_u8(o, p->revive_seq[i]);
            if (p->revive_seq[i]) mp_put_u32(o, p->revive_hp[i]), mp_put_u8(o, p->revive_buff[i]);
        }
        for (int i = 0; i < MP_CHARS; i++) mp_put_u8(o, p->cleanse_seq[i]);
        mp_put_u8(o, p->grants_n);
        for (int i = 0; i < p->grants_n; i++) {
            mp_put_u8(o, p->grants[i].target), mp_put_u8(o, p->grants[i].seq);
            status_put(o, &p->grants[i].st);
        }
    }
    mp_put_u8(o, p->fused);
    if (p->fused) {
        mp_put_u8(o, p->fused_forms);
        for (int pair = 0; pair < 3; pair++) {
            if (p->fused & (3 << (2 * pair))) mp_put_u8(o, p->fused_heat[pair]);
        }
    }
    put_f32(o, p->gauge);
    if (has_chain) {
        mp_put_u32(o, p->chain_session), mp_put_u8(o, p->chain_offer);
        mp_put_u8(o, p->round), mp_put_u8(o, p->picks), mp_put_str(o, p->picker);
        mp_put_u8(o, p->chain_phase), mp_put_u8(o, p->chain_cur[0]), mp_put_u8(o, p->chain_cur[1]), mp_put_u8(o, p->chain_target), mp_put_u8(o, p->chain_timer);
        for (const MpPick *k = p->pick; k < p->pick + MP_PICKS; k++) {
            mp_put_u8(o, k->menu), mp_put_u8(o, k->cursor[0]), mp_put_u8(o, k->cursor[1]), put_u16(o, k->buttons);
            mp_put_u8(o, k->art);
        }
        if (wflags & MP_POSE_CHAIN) {
            mp_put_u8(o, p->chain_mode);
            mp_put_u8(o, p->chain_alive_mask);
            for (int slot = 0; slot < MP_CHARS; slot++) {
                mp_put_u8(o, p->chain_roster[slot]);
            }
        }
        mp_put_u8(o, p->chain_pair[0]), mp_put_u8(o, p->chain_pair[1]);
        for (int r = 0; r < 2; r++)
            for (int i = 0; i < MP_ORDERS; i++) mp_put_u8(o, p->orders[r][i]);
        mp_put_u8(o, p->chain_checked), mp_put_u8(o, p->chain_ended);
        for (int i = 0; i < MP_CHARS; i++) put_u16(o, p->tp[i]);
        mp_put_u32(o, p->chain_score), mp_put_u8(o, p->chain_scored), mp_put_u8(o, p->chain_used_mask), mp_put_u32(o, p->chain_damage), put_u16(o, p->chain_hit_mask);
        mp_put_u32(o, p->chain_order_tp);
        mp_put_u32(o, p->chain_art_tp);
        mp_put_u8(o, p->chain_outcome.status);
        if (p->chain_outcome.status) {
            put_u16(o, p->chain_outcome.ratio);
            mp_put_u8(o, p->chain_outcome.round);
            mp_put_u8(o, p->chain_outcome.pick);
            mp_put_u32(o, p->chain_outcome.tp);
            mp_put_u32(o, p->chain_outcome.gain);
        }
        if (p->chain_outcome.status == 2) {
            for (size_t index = 0; index < sizeof p->chain_outcome.data; index++) {
                mp_put_u8(o, p->chain_outcome.data[index]);
            }
        }
        // The picker's last outcomes: a u8 mask of the entries present, then each as chain_outcome is.
        uint8_t past = 0;
        for (int k = 0; k < MP_CHAIN_PAST; k++) past |= (uint8_t)((p->chain_past[k].status != 0) << k);
        mp_put_u8(o, past);
        for (int k = 0; k < MP_CHAIN_PAST; k++) {
            const MpChainOutcome *q = &p->chain_past[k];
            if (!q->status) continue;
            mp_put_u8(o, q->status), put_u16(o, q->ratio), mp_put_u8(o, q->round), mp_put_u8(o, q->pick);
            mp_put_u32(o, q->tp), mp_put_u32(o, q->gain);
            if (q->status == 2)
                for (size_t index = 0; index < sizeof q->data; index++) mp_put_u8(o, q->data[index]);
        }
        mp_put_u8(o, p->chain_finisher_ready);
        mp_put_u8(o, p->chain_reactivation.round);
        if (p->chain_reactivation.round) {
            mp_put_u8(o, p->chain_reactivation.paired);
            if (p->chain_reactivation.paired) {
                mp_put_u8(o, p->chain_reactivation.group);
                mp_put_u8(o, p->chain_reactivation.spent);
            }
            for (int slot = 0; slot < MP_CHARS; slot++) {
                mp_put_u32(o, p->chain_reactivation.fighter[slot]);
            }
        }
        mp_put_u8(o, p->chain_overkill_active);
        if (p->chain_overkill_active) mp_put_u32(o, p->chain_overkill[0]), mp_put_u32(o, p->chain_overkill[1]);
    }
    mp_put_u32(o, p->sample_ms);
    if (p->flags & MP_POSE_BATTLE) mp_put_u32(o, p->state_ms);
    // Bit 1 of the watching byte: the main-story purposes follow (an idle pose stays compact without them).
    int has_purpose = p->purpose[0] || p->purpose[1];
    put_u16(o, p->story), mp_put_u32(o, p->set), mp_put_u8(o, (p->watching & 1) | has_purpose << 1);
    if (has_purpose) mp_put_u32(o, p->purpose[0]), mp_put_u32(o, p->purpose[1]);
    if (has_event) {
        mp_put_str(o, p->event), mp_put_u8(o, p->presses);
        mp_put_u32(o, p->event_id), put_u16(o, p->event_held), mp_put_u8(o, p->event_follower);
        for (int i = 0; i < MP_STORY_RING; i++) put_u16(o, p->press_ring[i]);
    }
    mp_put_u32(o, p->baseline);
    if (p->timed) mp_put_u32(o, p->relay_offset_ms);
}

int mp_pose_get(MpPose *p, MpIn *in) {
    *p = (MpPose){0};
    p->map = mp_get_u32(in);
    for (int i = 0; i < 3; i++) p->pos[i] = get_f32(in);
    p->yaw = get_f32(in);
    p->chr = (int8_t)mp_get_i8(in);
    uint8_t wflags = (uint8_t)mp_get_u8(in);
    p->flags = (uint8_t)(wflags & ~(MP_POSE_HAS_HEALED | MP_POSE_HAS_CHAIN | MP_POSE_HAS_EVENT));
    p->clock = get_u16(in), p->weather = (uint8_t)mp_get_u8(in), p->region[0] = get_u16(in), p->region[1] = get_u16(in);
    p->mot_hash = mp_get_u32(in), p->mot_time_q = get_u16(in), p->move_speed_q = get_u16(in);
    p->foes_n = (uint8_t)mp_get_u8(in);
    if (p->foes_n > MP_FOES || p->clock >= 24 * 60 || (p->map && p->chr < 0)) return 0;
    for (int i = 0; i < p->foes_n; i++) {
        MpFoe *f = &p->foes[i];
        f->type = mp_get_u32(in);
        for (int k = 0; k < 3; k++) f->home[k] = get_f32(in);
        for (int k = 0; k < 3; k++) f->pos[k] = get_f32(in);
        f->yaw = get_f32(in);
        f->hp = mp_get_u32(in), f->max_hp = mp_get_u32(in), f->dealt = mp_get_u32(in), f->shield_dealt = mp_get_u32(in);
        f->runs = (uint8_t)mp_get_u8(in), f->nth = (uint8_t)mp_get_u8(in), f->level = (uint8_t)mp_get_u8(in);
        uint8_t fflags = (uint8_t)mp_get_u8(in);
        f->elite = fflags & 1;
        f->enraged = (fflags >> 1) & 1;
        f->react = (uint8_t)mp_get_u8(in), f->react_seq = (uint8_t)mp_get_u8(in), f->react_ev = (uint8_t)mp_get_u8(in);
        f->react_kb = (uint8_t)mp_get_u8(in), f->react_applier = (uint8_t)mp_get_u8(in);
        if (f->react > 8 || f->react_ev > 8 || (f->react_applier >= MP_CHARS && f->react_applier != 0xffu)) return 0;
        f->react_rem_q = get_u16(in), f->react_max_q = get_u16(in), f->calm_q = get_u16(in);
        f->dispel_seq = (uint8_t)mp_get_u8(in), f->wake_seq = (uint8_t)mp_get_u8(in);
        f->mot_hash = mp_get_u32(in), f->mot_time_q = get_u16(in), f->move_speed_q = get_u16(in);
        f->action.seq = (uint8_t)mp_get_u8(in), f->action.kind = (uint8_t)mp_get_u8(in), f->action.slot = (uint8_t)mp_get_u8(in);
        f->action.target = (uint8_t)mp_get_u8(in), f->aggro_target = (uint8_t)mp_get_u8(in);
        uint8_t amask = (uint8_t)mp_get_u8(in);
        for (int s = 0; s < MP_CHARS; s++)
            if (amask & (1u << s)) f->aggro[s] = mp_get_u32(in);
        f->st_n = (uint8_t)mp_get_u8(in);
        if (!status_list_get(f->st, f->st_n, MP_NATIVE_STATUS_SLOTS, in)) return 0;
    }
    p->mates_n = (uint8_t)mp_get_u8(in);
    if (p->mates_n > MP_CHARS) return 0;
    unsigned slots = 0;
    for (int i = 0; i < p->mates_n; i++) {
        MpMate *m = &p->mates[i];
        m->slot = (int8_t)mp_get_i8(in);
        for (int k = 0; k < 3; k++) m->pos[k] = get_f32(in);
        m->yaw = get_f32(in), m->hp = mp_get_u32(in), m->max_hp = mp_get_u32(in);
        m->mot_hash = mp_get_u32(in), m->mot_time_q = get_u16(in);
        m->move_speed_q = get_u16(in), m->mot_flags = (uint8_t)mp_get_u8(in);
        m->action.seq = (uint8_t)mp_get_u8(in), m->action.kind = (uint8_t)mp_get_u8(in), m->action.slot = (uint8_t)mp_get_u8(in);
        m->action.fusion = (uint8_t)mp_get_u8(in), m->action.target = (uint8_t)mp_get_u8(in);
        m->st_n = (uint8_t)mp_get_u8(in);
        if (m->slot < 0 || m->slot >= MP_CHARS || (slots & (1u << m->slot)) || !status_list_get(m->st, m->st_n, MP_STATUS_MAX, in)) return 0;
        slots |= 1u << m->slot;
    }
    if (wflags & MP_POSE_HAS_HEALED) {
        for (int i = 0; i < MP_CHARS; i++) p->healed[i] = mp_get_u32(in);
        for (int i = 0; i < MP_CHARS; i++) {
            p->revive_seq[i] = (uint8_t)mp_get_u8(in);
            if (p->revive_seq[i]) p->revive_hp[i] = mp_get_u32(in), p->revive_buff[i] = (uint8_t)mp_get_u8(in);
            if (p->revive_buff[i] & ~4) return 0;   // the status row a revival grants: 4 or none
        }
        for (int i = 0; i < MP_CHARS; i++) p->cleanse_seq[i] = (uint8_t)mp_get_u8(in);
        p->grants_n = (uint8_t)mp_get_u8(in);
        if (p->grants_n > MP_GRANTS) return 0;
        for (int i = 0; i < p->grants_n; i++) {
            p->grants[i].target = (uint8_t)mp_get_u8(in);
            p->grants[i].seq = (uint8_t)mp_get_u8(in);
            if (p->grants[i].target >= MP_CHARS || !status_get(&p->grants[i].st, in)) return 0;
        }
    }
    p->fused = (uint8_t)mp_get_u8(in);
    if (p->fused) {
        p->fused_forms = (uint8_t)mp_get_u8(in);
        if (p->fused > 0x3f || p->fused_forms > 7) return 0;
        for (int pair = 0; pair < 3; pair++) {
            int owners = (p->fused >> (2 * pair)) & 3;
            if (owners == 3 || (!owners && (p->fused_forms & (1 << pair)))) return 0;
            if (owners) p->fused_heat[pair] = (uint8_t)mp_get_u8(in);
        }
    }
    p->gauge = get_f32(in);
    if (wflags & MP_POSE_HAS_CHAIN) {
        p->chain_session = mp_get_u32(in), p->chain_offer = (uint8_t)mp_get_u8(in);
        p->round = (uint8_t)mp_get_u8(in), p->picks = (uint8_t)mp_get_u8(in), mp_get_str(in, p->picker);
        p->chain_phase = (uint8_t)mp_get_u8(in), p->chain_cur[0] = (uint8_t)mp_get_u8(in), p->chain_cur[1] = (uint8_t)mp_get_u8(in);
        p->chain_target = (uint8_t)mp_get_u8(in);
        p->chain_timer = (uint8_t)mp_get_u8(in);
        if (p->chain_target > p->foes_n || p->chain_timer > MP_PICK_SECONDS + 1) return 0;
        for (MpPick *k = p->pick; k < p->pick + MP_PICKS; k++) {
            k->menu = (uint8_t)mp_get_u8(in), k->cursor[0] = (uint8_t)mp_get_u8(in), k->cursor[1] = (uint8_t)mp_get_u8(in);
            k->buttons = get_u16(in);
            k->art = (uint8_t)mp_get_u8(in);
            if (k->art > 3) return 0;
        }
        if (wflags & MP_POSE_CHAIN) {
            p->chain_mode = (uint8_t)mp_get_u8(in);
            if (p->chain_mode > 3) return 0;
            p->chain_alive_mask = (uint8_t)mp_get_u8(in);
            for (int slot = 0; slot < MP_CHARS; slot++) {
                uint8_t fighter = (uint8_t)mp_get_u8(in);
                if (fighter && ((slot && !p->chain_roster[slot - 1]) || memchr(p->chain_roster, fighter, slot))) return 0;
                p->chain_roster[slot] = fighter;
            }
        }
        p->chain_pair[0] = (uint8_t)mp_get_u8(in), p->chain_pair[1] = (uint8_t)mp_get_u8(in);
        for (int r = 0; r < 2; r++)
            for (int i = 0; i < MP_ORDERS; i++) p->orders[r][i] = (uint8_t)mp_get_u8(in);
        if (p->orders[0][MP_ORDERS - 1] > 3 || p->orders[1][MP_ORDERS - 1] > 3 || p->chain_offer > p->round + 1) return 0;
        p->chain_checked = (uint8_t)mp_get_u8(in), p->chain_ended = (uint8_t)mp_get_u8(in);
        if (p->chain_checked > p->picks || p->chain_ended > 1) return 0;
        for (int i = 0; i < MP_CHARS; i++) p->tp[i] = get_u16(in);
        p->chain_score = mp_get_u32(in), p->chain_scored = (uint8_t)mp_get_u8(in);
        p->chain_used_mask = (uint8_t)mp_get_u8(in), p->chain_damage = mp_get_u32(in), p->chain_hit_mask = get_u16(in);
        if (p->chain_scored > p->picks || (p->chain_hit_mask >> p->foes_n)) return 0;
        p->chain_order_tp = mp_get_u32(in);
        p->chain_art_tp = mp_get_u32(in);
        p->chain_outcome.status = (uint8_t)mp_get_u8(in);
        if (p->chain_outcome.status > 2) return 0;
        if (p->chain_outcome.status) {
            p->chain_outcome.ratio = get_u16(in);
            p->chain_outcome.round = (uint8_t)mp_get_u8(in);
            p->chain_outcome.pick = (uint8_t)mp_get_u8(in);
            p->chain_outcome.tp = mp_get_u32(in);
            p->chain_outcome.gain = mp_get_u32(in);
        }
        if (p->chain_outcome.status == 2) {
            for (size_t index = 0; index < sizeof p->chain_outcome.data; index++) {
                p->chain_outcome.data[index] = (uint8_t)mp_get_u8(in);
            }
            if (!p->chain_outcome.data[4] || p->chain_outcome.data[4] > 3 || p->chain_outcome.data[8] > MP_CHARS) return 0;
        }
        uint8_t past = (uint8_t)mp_get_u8(in);
        if (past >> MP_CHAIN_PAST) return 0;
        for (int k = 0; k < MP_CHAIN_PAST; k++) {
            MpChainOutcome *q = &p->chain_past[k];
            if (!(past >> k & 1)) continue;
            q->status = (uint8_t)mp_get_u8(in);
            if (!q->status || q->status > 2) return 0;
            q->ratio = get_u16(in);
            q->round = (uint8_t)mp_get_u8(in);
            q->pick = (uint8_t)mp_get_u8(in);
            q->tp = mp_get_u32(in);
            q->gain = mp_get_u32(in);
            if (q->pick % MP_CHAIN_PAST != k || q->round > p->round) return 0;
            if (q->status == 2) {
                for (size_t index = 0; index < sizeof q->data; index++) q->data[index] = (uint8_t)mp_get_u8(in);
                if (!q->data[4] || q->data[4] > 3 || q->data[8] > MP_CHARS) return 0;
            }
        }
        p->chain_finisher_ready = (uint8_t)mp_get_u8(in);
        if (p->chain_finisher_ready > p->picks) return 0;
        p->chain_reactivation.round = (uint8_t)mp_get_u8(in);
        if (p->chain_reactivation.round) {
            p->chain_reactivation.paired = (uint8_t)mp_get_u8(in);
            if (p->chain_reactivation.paired > 2) return 0;
            if (p->chain_reactivation.paired) {
                p->chain_reactivation.group = (uint8_t)mp_get_u8(in);
                p->chain_reactivation.spent = (uint8_t)mp_get_u8(in);
                if (p->chain_reactivation.spent >> MP_CHARS) return 0;
            }
            for (int slot = 0; slot < MP_CHARS; slot++) {
                p->chain_reactivation.fighter[slot] = mp_get_u32(in);
                uint8_t flags = (uint8_t)(p->chain_reactivation.fighter[slot] >> 24);
                if (p->chain_reactivation.fighter[slot] && (!(flags & MP_CHAIN_FIGHTER_PRESENT) || (flags & ~(MP_CHAIN_FIGHTER_PRESENT | MP_CHAIN_REACTIVATION_FLAGS)))) return 0;
            }
        }
        p->chain_overkill_active = (uint8_t)mp_get_u8(in);
        if (p->chain_overkill_active > 1) return 0;
        if (p->chain_overkill_active) p->chain_overkill[0] = mp_get_u32(in), p->chain_overkill[1] = mp_get_u32(in);
    }
    p->sample_ms = mp_get_u32(in);
    p->state_ms = (wflags & MP_POSE_BATTLE) ? mp_get_u32(in) : p->sample_ms;
    p->story = get_u16(in), p->set = mp_get_u32(in);
    uint32_t watch_byte = mp_get_u8(in);
    if (watch_byte > 3) return 0;
    p->watching = (uint8_t)(watch_byte & 1);
    p->purpose[0] = watch_byte & 2 ? mp_get_u32(in) : 0, p->purpose[1] = watch_byte & 2 ? mp_get_u32(in) : 0;
    if (wflags & MP_POSE_HAS_EVENT) {
        mp_get_str(in, p->event), p->presses = (uint8_t)mp_get_u8(in);
        p->event_id = mp_get_u32(in), p->event_held = get_u16(in), p->event_follower = (uint8_t)mp_get_u8(in);
        if (!p->event[0] || !p->event_id || p->event_follower > 1) return 0;
        for (int i = 0; i < MP_STORY_RING; i++) p->press_ring[i] = get_u16(in);
    }
    p->baseline = mp_get_u32(in);
    if (in->p != in->end) {
        p->timed = 1;
        p->relay_offset_ms = mp_get_u32(in);
    }
    return mp_get_done(in);
}

// A probe is echoed immediately. The shortest recent round trip is least affected by queueing.
void mp_clock_sample(MpClock *clock, uint64_t sent_ns, uint32_t relay_ms, uint64_t received_ns) {
    if (received_ns < sent_ns || received_ns - sent_ns >= 1000000000ull) return;
    uint64_t rtt = received_ns - sent_ns;
    unsigned slot = clock->next;
    clock->samples[slot].rtt_ns = rtt;
    clock->samples[slot].offset_ms = relay_ms - (uint32_t)((sent_ns + rtt / 2) / 1000000);
    clock->next = (slot + 1) % 8;
    if (clock->count < 8) clock->count++;
    for (unsigned index = 0; index < clock->count; index++) {
        if (clock->samples[index].rtt_ns < clock->samples[slot].rtt_ns) slot = index;
    }
    clock->offset_ms = clock->samples[slot].offset_ms;
}

uint64_t mp_clock_capture(const MpClock *clock, const MpPose *pose, uint32_t sample_ms, uint64_t received_ns) {
    if (!pose->timed || !clock->count) return 0;
    uint32_t now_ms = (uint32_t)(received_ns / 1000000);
    int32_t age_ms = (int32_t)(now_ms + clock->offset_ms - sample_ms - pose->relay_offset_ms);
    if (age_ms <= 0) return received_ns;
    uint64_t age_ns = (uint64_t)age_ms * 1000000;
    return age_ns < received_ns ? received_ns - age_ns : 0;
}

static int position_jump(const float a[3], const float b[3]) {
    float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return x * x + y * y + z * z > 64.0f;
}

static int same_roster(const MpPose *a, const MpPose *b) {
    if (a->map != b->map || a->chr != b->chr || a->foes_n != b->foes_n || a->mates_n != b->mates_n ||
        b->mates_n > MP_CHARS || b->foes_n > MP_FOES) return 0;
    for (int index = 0; index < b->mates_n; index++) {
        if (a->mates[index].slot != b->mates[index].slot) return 0;
    }
    for (int index = 0; index < b->foes_n; index++) {
        const MpFoe *x = &a->foes[index], *y = &b->foes[index];
        if (x->type != y->type || x->nth != y->nth || memcmp(x->home, y->home, sizeof x->home)) return 0;
    }
    return 1;
}

int mp_pose_jumped(const MpPose *a, const MpPose *b) {
    if (!same_roster(a, b) || position_jump(a->pos, b->pos)) return 1;
    for (int index = 0; index < b->mates_n; index++) {
        if (position_jump(a->mates[index].pos, b->mates[index].pos)) return 1;
    }
    for (int index = 0; index < b->foes_n; index++) {
        if (position_jump(a->foes[index].pos, b->foes[index].pos)) return 1;
    }
    return 0;
}

// Normal countdowns are refreshed by periodic full poses. Starts, extensions and expirations go immediately.
static int timer_changed(uint16_t before, uint16_t now) {
    return now > before || (!now && before) || (before == UINT16_MAX && now != before);
}

static int effect_changed(const MpEffect *a, const MpEffect *b) {
    return a->row != b->row || a->applier != b->applier || timer_changed(a->rem_q, b->rem_q) ||
           a->init_q != b->init_q || a->param0 != b->param0 || a->param1 != b->param1 || a->param2 != b->param2;
}

static int effects_changed(const MpEffect *a, const MpEffect *b, unsigned count) {
    for (unsigned index = 0; index < count; index++) {
        if (effect_changed(&a[index], &b[index])) return 1;
    }
    return 0;
}

int mp_pose_needs_keyframe(const MpPose *a, const MpPose *b) {
    if (!a->map || ((a->flags ^ b->flags) & ~MP_POSE_DRAWN) ||
        a->region[0] != b->region[0] || a->region[1] != b->region[1] || a->weather != b->weather || a->clock != b->clock ||
        a->fused != b->fused || a->fused_forms != b->fused_forms || a->gauge != b->gauge || a->story != b->story || a->set != b->set || a->watching != b->watching ||
        a->purpose[0] != b->purpose[0] || a->purpose[1] != b->purpose[1] || strncmp(a->event, b->event, MP_NAME) ||
        a->grants_n != b->grants_n || b->grants_n > MP_GRANTS || mp_pose_jumped(a, b)) return 1;
    for (int pair = 0; pair < 3; pair++) {
        uint8_t was = a->fused_heat[pair], now = b->fused_heat[pair];
        if ((b->fused & (3 << (2 * pair))) && ((was >= 230) != (now >= 230) || (was == 255) != (now == 255))) return 1;
    }
    if (b->event[0] && (a->event_id != b->event_id || a->event_held != b->event_held || a->event_follower != b->event_follower ||
        a->presses != b->presses || memcmp(a->press_ring, b->press_ring, sizeof a->press_ring))) return 1;
    if (a->chain_session != b->chain_session || a->chain_offer != b->chain_offer || a->round != b->round || a->chain_phase != b->chain_phase) return 1;
    if ((b->flags & MP_POSE_CHAIN) || b->round || b->chain_phase) {
        if (a->chain_reactivation.round != b->chain_reactivation.round || (b->chain_reactivation.round &&
            (a->chain_reactivation.paired != b->chain_reactivation.paired || a->chain_reactivation.group != b->chain_reactivation.group ||
             a->chain_reactivation.spent != b->chain_reactivation.spent || memcmp(a->chain_reactivation.fighter, b->chain_reactivation.fighter, sizeof b->chain_reactivation.fighter)))) return 1;
        if (a->chain_finisher_ready != b->chain_finisher_ready || a->chain_order_tp != b->chain_order_tp || a->chain_art_tp != b->chain_art_tp ||
            a->chain_outcome.status != b->chain_outcome.status) return 1;
        if ((b->flags & MP_POSE_CHAIN) && memcmp(a->chain_roster, b->chain_roster, sizeof b->chain_roster)) return 1;
        if (b->chain_outcome.status && (a->chain_outcome.round != b->chain_outcome.round || a->chain_outcome.pick != b->chain_outcome.pick ||
            a->chain_outcome.ratio != b->chain_outcome.ratio || a->chain_outcome.tp != b->chain_outcome.tp || a->chain_outcome.gain != b->chain_outcome.gain)) return 1;
        if (b->chain_outcome.status == 2 && memcmp(a->chain_outcome.data, b->chain_outcome.data, sizeof b->chain_outcome.data)) return 1;
        if (!mp_name_eq(a->picker, b->picker) || a->picks != b->picks || a->chain_target != b->chain_target || a->chain_timer != b->chain_timer || a->chain_mode != b->chain_mode || memcmp(a->chain_cur, b->chain_cur, sizeof a->chain_cur) ||
            memcmp(a->orders, b->orders, sizeof a->orders) || memcmp(a->tp, b->tp, sizeof a->tp) ||
            memcmp(a->chain_pair, b->chain_pair, sizeof a->chain_pair) || a->chain_score != b->chain_score || a->chain_scored != b->chain_scored || a->chain_checked != b->chain_checked || a->chain_ended != b->chain_ended ||
            a->chain_used_mask != b->chain_used_mask || a->chain_alive_mask != b->chain_alive_mask ||
            a->chain_damage != b->chain_damage || a->chain_hit_mask != b->chain_hit_mask || a->chain_overkill_active != b->chain_overkill_active ||
            memcmp(a->chain_overkill, b->chain_overkill, sizeof a->chain_overkill)) return 1;
        for (int index = 0; index < MP_PICKS; index++) {
            const MpPick *x = &a->pick[index], *y = &b->pick[index];
            if (x->menu != y->menu || x->buttons != y->buttons || x->art != y->art || memcmp(x->cursor, y->cursor, sizeof x->cursor)) return 1;
        }
    }
    if (memcmp(a->healed, b->healed, sizeof a->healed) || memcmp(a->revive_seq, b->revive_seq, sizeof a->revive_seq) ||
        memcmp(a->revive_hp, b->revive_hp, sizeof a->revive_hp) || memcmp(a->revive_buff, b->revive_buff, sizeof a->revive_buff) ||
        memcmp(a->cleanse_seq, b->cleanse_seq, sizeof a->cleanse_seq)) return 1;
    for (int index = 0; index < b->grants_n; index++) {
        const MpGrant *x = &a->grants[index], *y = &b->grants[index];
        if (x->target != y->target || x->seq != y->seq || effect_changed(&x->st, &y->st)) return 1;
    }
    for (int index = 0; index < b->mates_n; index++) {
        const MpMate *x = &a->mates[index], *y = &b->mates[index];
        if (x->hp != y->hp || x->max_hp != y->max_hp || ((x->mot_flags ^ y->mot_flags) & ~1u) || x->action.seq != y->action.seq ||
            x->action.kind != y->action.kind || x->action.slot != y->action.slot || x->action.fusion != y->action.fusion || x->action.target != y->action.target ||
            x->st_n != y->st_n || y->st_n > MP_STATUS_MAX || effects_changed(x->st, y->st, y->st_n)) return 1;
    }
    for (int index = 0; index < b->foes_n; index++) {
        const MpFoe *x = &a->foes[index], *y = &b->foes[index];
        if (x->hp != y->hp || x->max_hp != y->max_hp ||
            x->dealt != y->dealt || x->shield_dealt != y->shield_dealt || x->runs != y->runs || x->level != y->level || x->elite != y->elite ||
            x->enraged != y->enraged || x->react != y->react || x->react_seq != y->react_seq || x->react_ev != y->react_ev ||
            x->react_kb != y->react_kb || x->react_applier != y->react_applier || timer_changed(x->react_rem_q, y->react_rem_q) ||
            x->react_max_q != y->react_max_q || timer_changed(x->calm_q, y->calm_q) || x->dispel_seq != y->dispel_seq || x->wake_seq != y->wake_seq ||
            x->action.seq != y->action.seq || x->action.kind != y->action.kind || x->action.slot != y->action.slot || x->action.target != y->action.target ||
            x->aggro_target != y->aggro_target || memcmp(x->aggro, y->aggro, sizeof x->aggro) || x->st_n != y->st_n ||
            y->st_n > MP_NATIVE_STATUS_SLOTS || effects_changed(x->st, y->st, y->st_n)) return 1;
    }
    return 0;
}

typedef struct {
    float pos[3], yaw;
    uint32_t mot_hash;
    uint16_t mot_time_q, move_speed_q;
    uint8_t drawn;
} Motion;

static void motion_put(MpOut *o, const float pos[3], float yaw, uint32_t hash, uint16_t time_q, uint16_t speed_q) {
    for (int index = 0; index < 3; index++) put_f32(o, pos[index]);
    put_f32(o, yaw);
    mp_put_u32(o, hash);
    put_u16(o, time_q);
    put_u16(o, speed_q);
}

void mp_motion_put(MpOut *o, const MpPose *p) {
    if (!p->baseline || !p->map || p->mates_n > MP_CHARS || p->foes_n > MP_FOES) {
        o->bad = 1;
        return;
    }
    // The controlled party member usually has the leader's exact motion within this same sample.
    int shared = 0;
    for (int index = 0; index < p->mates_n; index++) {
        const MpMate *m = &p->mates[index];
        if (!memcmp(m->pos, p->pos, sizeof m->pos) && !memcmp(&m->yaw, &p->yaw, sizeof m->yaw) &&
            m->mot_hash == p->mot_hash && m->mot_time_q == p->mot_time_q && m->move_speed_q == p->move_speed_q &&
            (m->mot_flags & 1u) == ((p->flags & MP_POSE_DRAWN) != 0)) {
            shared = index + 1;
            break;
        }
    }
    mp_put_u32(o, p->baseline);
    mp_put_u32(o, p->sample_ms);
    mp_put_u8(o, p->mates_n | (shared << 3));
    mp_put_u8(o, p->foes_n);
    motion_put(o, p->pos, p->yaw, p->mot_hash, p->mot_time_q, p->move_speed_q);
    mp_put_u8(o, (p->flags & MP_POSE_DRAWN) != 0);
    for (int index = 0; index < p->mates_n; index++) {
        if (index + 1 == shared) continue;
        const MpMate *m = &p->mates[index];
        motion_put(o, m->pos, m->yaw, m->mot_hash, m->mot_time_q, m->move_speed_q);
        mp_put_u8(o, m->mot_flags & 1u);
    }
    for (int index = 0; index < p->foes_n; index++) {
        const MpFoe *f = &p->foes[index];
        motion_put(o, f->pos, f->yaw, f->mot_hash, f->mot_time_q, f->move_speed_q);
    }
}

// The motion fields are the same on a pose, party member and enemy, with different combat fields between them.
#define COPY_MOTION(to, from) do { \
    memcpy((to)->pos, (from)->pos, sizeof (to)->pos); \
    (to)->yaw = (from)->yaw; \
    (to)->mot_hash = (from)->mot_hash; \
    (to)->mot_time_q = (from)->mot_time_q; \
    (to)->move_speed_q = (from)->move_speed_q; \
} while (0)

static int newer(uint32_t value, uint32_t last) {
    return value != last && value - last <= INT32_MAX;
}

int mp_pose_keep_motion(MpPose *full, const MpPose *current) {
    if (!full->map || !full->baseline || full->baseline != current->baseline || !newer(current->sample_ms, full->sample_ms) || !same_roster(full, current)) return 0;
    full->sample_ms = current->sample_ms;
    COPY_MOTION(full, current);
    full->flags = (full->flags & ~MP_POSE_DRAWN) | (current->flags & MP_POSE_DRAWN);
    for (int index = 0; index < full->mates_n; index++) {
        MpMate *to = &full->mates[index];
        const MpMate *from = &current->mates[index];
        COPY_MOTION(to, from);
        to->mot_flags = (to->mot_flags & ~1u) | (from->mot_flags & 1u);
    }
    for (int index = 0; index < full->foes_n; index++) {
        COPY_MOTION(&full->foes[index], &current->foes[index]);
    }
    return 1;
}

int mp_motion_get(MpPose *p, MpIn *in) {
    uint32_t baseline = mp_get_u32(in);
    uint32_t sample = mp_get_u32(in);
    int roster = mp_get_u8(in);
    int mates = roster & 7, shared = roster >> 3;
    int foes = mp_get_u8(in);
    if (!p->map || !baseline || p->baseline != baseline || !newer(sample, p->sample_ms) ||
        mates != p->mates_n || shared > mates || foes != p->foes_n || foes > MP_FOES) return 0;
    Motion actors[1 + MP_CHARS + MP_FOES];
    for (int index = 0; index < 1 + mates + foes; index++) {
        Motion *m = &actors[index];
        if (shared && index == shared) {
            *m = actors[0];
            continue;
        }
        for (int axis = 0; axis < 3; axis++) m->pos[axis] = get_f32(in);
        m->yaw = get_f32(in);
        m->mot_hash = mp_get_u32(in);
        m->mot_time_q = get_u16(in);
        m->move_speed_q = get_u16(in);
        if (index <= mates) {
            m->drawn = (uint8_t)mp_get_u8(in);
            if (m->drawn > 1) return 0;
        }
    }
    if (!mp_get_done(in)) return 0;
    p->sample_ms = sample;
    COPY_MOTION(p, actors);
    p->flags = (p->flags & ~MP_POSE_DRAWN) | (actors[0].drawn ? MP_POSE_DRAWN : 0);
    for (int index = 0; index < mates; index++) {
        MpMate *m = &p->mates[index];
        const Motion *motion = &actors[1 + index];
        COPY_MOTION(m, motion);
        m->mot_flags = (m->mot_flags & ~1u) | motion->drawn;
    }
    for (int index = 0; index < foes; index++) {
        MpFoe *f = &p->foes[index];
        COPY_MOTION(f, &actors[1 + mates + index]);
    }
    return 1;
}
#undef COPY_MOTION

// UDP can overtake the TCP pose establishing its roster. Keep at most the newest such sample per sender.
void mp_motion_defer(MpPendingMotion *pending, const MpPose *current, MpIn in, uint64_t received_ns) {
    if (in.bad || !in.p || in.p == in.end) return;
    const uint8_t *data = in.p;
    size_t size = (size_t)(in.end - data);
    uint32_t baseline = mp_get_u32(&in);
    uint32_t sample = mp_get_u32(&in);
    int roster = mp_get_u8(&in), mates = roster & 7, shared = roster >> 3;
    int foes = mp_get_u8(&in);
    if (in.bad || !baseline || shared > mates || foes > MP_FOES || size != (size_t)(35 + 25 * (mates - !!shared) + 24 * foes)) return;
    if (current && current->baseline && !newer(baseline, current->baseline)) return;
    if (pending->size && !(baseline == pending->baseline ? newer(sample, pending->sample_ms) : newer(baseline, pending->baseline))) return;
    memcpy(pending->bytes, data, size);
    pending->size = (uint16_t)size;
    pending->baseline = baseline;
    pending->sample_ms = sample;
    pending->received_ns = received_ns;
}

int mp_motion_resume(MpPendingMotion *pending, const MpPose *full, MpIn *in) {
    if (!pending->size) return 0;
    if (pending->baseline != full->baseline) {
        if (!full->baseline || !newer(pending->baseline, full->baseline)) pending->size = 0;
        return 0;
    }
    *in = (MpIn){pending->bytes, pending->bytes + pending->size, 0};
    pending->size = 0;
    return full->map && newer(pending->sample_ms, full->sample_ms);
}

// u8 members (0: no party), u8 mode, per member: name, u8 has, u8 share, u8 busy, i8 current; per character: i8 owner.
void mp_party_put(MpOut *o, const MpParty *p) {
    if (p && (p->n < 0 || p->n > MP_PLAYERS)) {
        o->bad = 1;
        return;
    }
    mp_put_u8(o, p ? p->n : 0);
    if (!p || !p->n) return;
    mp_put_u8(o, p->mode);
    for (int i = 0; i < p->n; i++) {
        const MpMember *m = &p->m[i];
        mp_put_str(o, m->name);
        mp_put_u8(o, m->has), mp_put_u8(o, m->share), mp_put_u8(o, m->busy), mp_put_u8(o, m->current);
    }
    for (int c = 0; c < mp_chars(p->mode); c++) mp_put_u8(o, p->owner[c]);
}

int mp_party_get(MpParty *p, MpIn *in) {
    MpParty t = {0};
    memset(t.claim, -1, sizeof t.claim);   // the relay's own: not on the wire
    t.n = mp_get_u8(in);
    if (t.n > MP_PLAYERS) return 0;
    if (t.n) {
        t.mode = mp_get_u8(in);
        if (t.mode >= MP_MODES) return 0;
        for (int i = 0; i < t.n; i++) {
            MpMember *m = &t.m[i];
            mp_get_str(in, m->name);
            if (!m->name[0]) return 0;
            m->has = (uint8_t)mp_get_u8(in), m->share = (uint8_t)mp_get_u8(in), m->busy = (uint8_t)mp_get_u8(in);
            m->current = (int8_t)mp_get_i8(in);
            if (m->current < -1 || m->current >= mp_chars(t.mode)) return 0;
        }
        for (int c = 0; c < MP_CHARS; c++) {
            t.owner[c] = (int8_t)(c < mp_chars(t.mode) ? mp_get_i8(in) : -1);
            if (t.owner[c] < -1 || t.owner[c] >= t.n) return 0;
        }
    }
    if (!mp_get_done(in)) return 0;
    *p = t;
    return 1;
}
