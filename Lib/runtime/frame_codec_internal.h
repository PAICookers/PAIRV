#ifndef RVRT_FRAME_CODEC_INTERNAL_H
#define RVRT_FRAME_CODEC_INTERNAL_H

#include "frame_codec.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RVRT_WF_TARGET_LCN_MAX 7U
#define RVRT_WF_TS_HI_WORD_OFFSET 28U
#define RVRT_WF_TS_LO_OFFSET 17U
#define RVRT_WF_TS_LO_MASK 0x7FU
#define RVRT_WF_AX_BITS 9U
#define RVRT_WF_AX_OFFSET 8U
#define RVRT_WF_AX_MASK 0x1FFU
#define RVRT_WF_PAYLOAD_MASK 0xFFU
#define RVRT_VOLT_LANE_BITS 8U
#define RVRT_VOLT_LANE_COUNT 4U
#define RVRT_VOLT_COMPLETE_MASK ((1U << RVRT_VOLT_LANE_COUNT) - 1U)

#if !RVRT_DISABLE_INPUT_CFG4
typedef struct rvrt_cfg4_input_plan_s {
    /* Each entry gives the length of the prefix to write in that SRAM row. */
    uint8_t row_words[1U << RVRT_WF_TARGET_LCN_MAX];
    uint32_t row_count;
    uint32_t frame_count;
} rvrt_cfg4_input_plan_t;

typedef struct rvrt_cfg4_input_cursor_s {
    uint32_t row;
    uint32_t word;
    uint32_t remaining;
} rvrt_cfg4_input_cursor_t;

rvrt_cfg4_input_layout_t
rvrt_locate_cfg4_input(const rvrt_artifact_view_t *artifact,
                       const rvrt_artifact_input_mapping_view_t *view);

/* OK selects CFG4, DONE is an empty window, UNSUPPORTED selects WORK1. */
rvrt_codec_status_t rvrt_plan_cfg4_input(const rvrt_cfg4_input_layout_t *layout,
                                         const uint8_t *input,
                                         uint32_t element_count,
                                         rvrt_cfg4_input_plan_t *plan);

uint32_t rvrt_encode_cfg4_input_chunk(const rvrt_cfg4_input_layout_t *layout,
                                      const rvrt_cfg4_input_plan_t *plan,
                                      rvrt_cfg4_input_cursor_t *cursor,
                                      uint32_t timestep, const uint8_t *input,
                                      rvrt_frame_t *frames, uint32_t capacity);
#endif

static inline rvrt_codec_status_t
rvrt_output_frame_address(const rvrt_artifact_output_mapping_view_t *view,
                          const rvrt_frame_t *frame, uint32_t *timestep,
                          uint32_t *axon_bit_idx)
{
    if ((view == NULL) || (frame == NULL) || (timestep == NULL) ||
        (axon_bit_idx == NULL)) {
        return RVRT_CODEC_STATUS_NULL_ARGUMENT;
    }
    if (view->target_lcn > RVRT_WF_TARGET_LCN_MAX) {
        return RVRT_CODEC_STATUS_UNSUPPORTED;
    }

    const uint32_t encoded_timestep =
        (((frame->high >> RVRT_WF_TS_HI_WORD_OFFSET) & 1U) << 7U) |
        ((frame->low >> RVRT_WF_TS_LO_OFFSET) & RVRT_WF_TS_LO_MASK);
    const uint32_t frame_axon =
        (frame->low >> RVRT_WF_AX_OFFSET) & RVRT_WF_AX_MASK;
    *timestep = encoded_timestep >> view->target_lcn;
    *axon_bit_idx = ((encoded_timestep << RVRT_WF_AX_BITS) | frame_axon) &
                    ((1U << (RVRT_WF_AX_BITS + view->target_lcn)) - 1U);
    return RVRT_CODEC_STATUS_OK;
}

static inline rvrt_codec_status_t
rvrt_store_voltage_lane(int32_t *output, size_t output_index,
                        size_t output_count, rvrt_voltage_decode_state_t *state,
                        size_t state_index, size_t state_count, uint32_t lane,
                        uint8_t payload, bool *written)
{
    if ((output_index >= output_count) || (state_index >= state_count) ||
        (lane >= RVRT_VOLT_LANE_COUNT)) {
        return RVRT_CODEC_STATUS_OUT_OF_RANGE;
    }

    rvrt_voltage_decode_state_t *const slot = &state[state_index];
    const uint8_t lane_mask = (uint8_t)(1U << lane);
    if ((slot->received_mask & lane_mask) != 0U) {
        return RVRT_CODEC_STATUS_BAD_VALUE;
    }
    if (slot->received_mask == 0U) {
        output[output_index] = 0;
    }
    output[output_index] =
        (int32_t)((uint32_t)output[output_index] |
                  ((uint32_t)payload << (lane * RVRT_VOLT_LANE_BITS)));
    slot->received_mask |= lane_mask;
    if (slot->received_mask == RVRT_VOLT_COMPLETE_MASK) {
        slot->received_mask = 0U;
        if (written != NULL) {
            *written = true;
        }
    }
    return RVRT_CODEC_STATUS_OK;
}

/*
 * Private runner support. This is deliberately not part of frame_codec.h:
 * applications either decode a complete DATA window or own a manual protocol
 * schedule, while only thread_runner needs timestamp-scattered incremental
 * RX. The caller supplies a complete sample window, so frames outside that
 * window are ignored without touching output or VOLTAGE lane state.
 */
rvrt_codec_status_t rvrt_decode_output_frames_incremental(
    const rvrt_artifact_output_mapping_view_t *view, const rvrt_frame_t *frames,
    uint32_t frame_count, uint32_t total_timesteps, uint8_t *output,
    size_t output_size, size_t output_stride,
    rvrt_voltage_decode_state_t *voltage_state,
    uint32_t voltage_state_capacity);

/* Verify address formulas once, outside IRQ. Noncanonical layouts use the
 * generic mapping decoder. These flags must only be used with this view. */
rvrt_codec_status_t
rvrt_output_fast_layout(const rvrt_artifact_output_mapping_view_t *view,
                        bool *data, bool *voltage);

/* O(1) scatter for a layout verified by rvrt_output_fast_layout(). Runner
 * validates sample capacity/alignment and rejects future timestamps first. */
rvrt_codec_status_t rvrt_decode_output_fast_frame(
    const rvrt_artifact_output_mapping_view_t *view, const rvrt_frame_t *frame,
    uint32_t total_timesteps, uint8_t *output, size_t output_size,
    size_t output_stride, rvrt_voltage_decode_state_t *voltage_state,
    uint32_t voltage_state_capacity);

#ifdef __cplusplus
}
#endif

#endif /* RVRT_FRAME_CODEC_INTERNAL_H */
