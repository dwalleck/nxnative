// Diagnostic overlay only; included after draw_sample and draw_image are defined.
static uint32_t ticket_layers(const struct draw_sample *sample)
{
    return image_layer_count(sample->image.array_layers, sample->image.cube);
}

static void ticket_texture_event(const struct draw_sample *sample, enum dm_ticket_event event,
                                 uint32_t second_id, uint64_t bytes)
{
    const struct draw_sample_key *key = &sample->key;
    const struct dm_ticket_texture texture = {
        sample->image.allocation_size, key->generation ? key->address : 0,
        key->generation ? (ticket_layers(sample) - 1u) * key->layer_stride + key->layer_bytes : 0,
        key->generation, key->id, key->kind, (uint32_t)sample->image.format,
    };
    dm_ticket_note(&texture, event, second_id, bytes);
}

#define TICKET_EVENT(sample, name, second, bytes) do { \
    if (dm_ticket_enabled) ticket_texture_event(sample, DM_TICKET_##name, second, bytes); \
} while (0)

static uint64_t ticket_copy_bytes(const struct draw_sample *sample)
{
    uint64_t bytes = 0;
    for (uint32_t mip = 0; mip < sample->image.levels; ++mip)
        bytes += (uint64_t)sample->levels[mip].row * sample->levels[mip].rows;
    return bytes * ticket_layers(sample);
}

static void ticket_fenced_samples(const struct dm_m4_draw *d)
{
    for (uint32_t i = 0; i < d->sample_count; ++i) {
        const struct draw_sample *sample = &d->samples[i];
        ticket_texture_event(sample, sample->ticket_work, 0, ticket_copy_bytes(sample));
    }
}
