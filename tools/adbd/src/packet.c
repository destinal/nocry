// SPDX-License-Identifier: MIT
/* nocry-adbd: message headers and the stream table. */
#include "adbd.h"

#include <string.h>

void msg_encode(uint8_t out[MSG_HEADER], const struct amessage *m)
{
    put_le32(out, m->command);
    put_le32(out + 4, m->arg0);
    put_le32(out + 8, m->arg1);
    put_le32(out + 12, m->data_length);
    put_le32(out + 16, m->data_check);
    put_le32(out + 20, m->magic);
}

void msg_decode(struct amessage *m, const uint8_t in[MSG_HEADER])
{
    m->command = get_le32(in);
    m->arg0 = get_le32(in + 4);
    m->arg1 = get_le32(in + 8);
    m->data_length = get_le32(in + 12);
    m->data_check = get_le32(in + 16);
    m->magic = get_le32(in + 20);
}

int msg_check(const struct amessage *m, uint32_t max_payload)
{
    if (m->magic != (m->command ^ 0xffffffffu))
        return -1;
    switch (m->command) {
    case A_SYNC: case A_CNXN: case A_AUTH: case A_OPEN:
    case A_OKAY: case A_CLSE: case A_WRTE: case A_STLS:
        break;
    default:
        return -1;
    }
    if (m->data_length > max_payload)
        return -2;
    return 0;
}

uint32_t msg_checksum(const uint8_t *data, size_t len)
{
    uint32_t sum = 0;
    while (len--)
        sum += *data++;
    return sum;
}

void st_init(struct stream_table *t)
{
    memset(t, 0, sizeof(*t));
    for (int i = 0; i < MAX_STREAMS; i++) {
        t->s[i].fd = -1;
        t->s[i].pi = -1;
    }
    t->next_id = 1;
}

struct stream *st_alloc(struct stream_table *t, uint32_t remote_id)
{
    struct stream *free_slot = NULL;
    if (remote_id == 0)
        return NULL;
    for (int i = 0; i < MAX_STREAMS; i++) {
        struct stream *s = &t->s[i];
        if (s->local_id == 0) {
            if (!free_slot)
                free_slot = s;
        } else if (s->remote_id == remote_id) {
            return NULL;
        }
    }
    if (!free_slot)
        return NULL;
    memset(free_slot, 0, sizeof(*free_slot));
    /* ids only go up, so a late message for a closed stream never finds a new one */
    free_slot->local_id = t->next_id++;
    if (t->next_id == 0)
        t->next_id = 1;
    free_slot->remote_id = remote_id;
    free_slot->fd = -1;
    free_slot->pi = -1;
    t->count++;
    return free_slot;
}

struct stream *st_find(struct stream_table *t, uint32_t local_id)
{
    if (local_id == 0)
        return NULL;
    for (int i = 0; i < MAX_STREAMS; i++)
        if (t->s[i].local_id == local_id)
            return &t->s[i];
    return NULL;
}

void st_free(struct stream_table *t, struct stream *s)
{
    if (s->local_id == 0)
        return;
    s->local_id = 0;
    s->remote_id = 0;
    s->fd = -1;
    s->pi = -1;
    s->wbuf = NULL;
    t->count--;
}
