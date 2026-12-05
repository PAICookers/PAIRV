#include "transport_io_internal.h"

#include "debug.h"
#include "frame_codec_internal.h"

#if !RVRT_DISABLE_INPUT_CFG4
static rvrt_codec_status_t
select_cfg4_input(rvrt_transport_t *session,
                  const rvrt_cfg4_input_layout_t *layout, const uint8_t *input,
                  size_t input_size, uint32_t element_count,
                  rvrt_cfg4_input_plan_t *plan)
{
    if (layout == NULL || layout->bit_width == 0U) {
        return RVRT_CODEC_STATUS_UNSUPPORTED;
    }
    if (input_size < element_count) {
        return RVRT_CODEC_STATUS_OUT_OF_RANGE;
    }

#if RVRT_ENABLE_STATS
    const rv_counter_t plan_start = __get_rv_cycle();
#else
    (void)session;
#endif
    const rvrt_codec_status_t choice =
        rvrt_plan_cfg4_input(layout, input, element_count, plan);
#if RVRT_ENABLE_STATS
    session->stats.input_encode_cycles += __get_rv_cycle() - plan_start;
#endif
    return choice;
}
#endif

rvrt_runtime_status_t rvrt_transport_send_input_timestep(
    rvrt_transport_t *session,
    const rvrt_artifact_input_mapping_view_t *mapping,
    const rvrt_cfg4_input_layout_t *layout, uint32_t timestep,
    const uint8_t *input, size_t input_size, rvrt_frame_t *workspace,
    uint32_t workspace_capacity)
{
    if ((session == NULL) || (mapping == NULL) || (input == NULL) ||
        (workspace == NULL) || (workspace_capacity == 0U)) {
        return RVRT_RUNTIME_RUNTIME_ERROR;
    }
    if (session->faulted) {
        return RVRT_RUNTIME_FAULTED;
    }

#if !RVRT_DISABLE_INPUT_CFG4
    rvrt_cfg4_input_plan_t plan;
    rvrt_cfg4_input_cursor_t packet = {0};
    const rvrt_codec_status_t choice = select_cfg4_input(
        session, layout, input, input_size, mapping->element_count, &plan);
    if (choice == RVRT_CODEC_STATUS_DONE) {
        return RVRT_RUNTIME_OK;
    }
    if (choice != RVRT_CODEC_STATUS_OK &&
        choice != RVRT_CODEC_STATUS_UNSUPPORTED) {
        return RVRT_RUNTIME_RUNTIME_ERROR;
    }
    uint32_t cfg4_left = choice == RVRT_CODEC_STATUS_OK ? plan.frame_count : 0U;
#else
    (void)layout;
#endif

    rvrt_input_cursor_t cursor = {0};
    rvrt_input_cursor_init(&cursor, timestep);
    while (1) {
        uint32_t frame_count = 0U;
        rvrt_codec_status_t codec_status;
#if RVRT_ENABLE_STATS
        const rv_counter_t encode_start = __get_rv_cycle();
#endif
#if !RVRT_DISABLE_INPUT_CFG4
        if (cfg4_left != 0U) {
            frame_count = rvrt_encode_cfg4_input_chunk(
                layout, &plan, &packet, timestep, input, workspace,
                workspace_capacity);
            codec_status = RVRT_CODEC_STATUS_BUFFER_FULL;
            if (frame_count >= cfg4_left) {
                codec_status = frame_count == cfg4_left
                                   ? RVRT_CODEC_STATUS_DONE
                                   : RVRT_CODEC_STATUS_BAD_VALUE;
            }
        } else
#endif
        {
            codec_status = rvrt_encode_input_chunk(
                mapping, &cursor, input, input_size, workspace,
                workspace_capacity, &frame_count);
        }
#if RVRT_ENABLE_STATS
        session->stats.input_encode_cycles += __get_rv_cycle() - encode_start;
#endif
        rvrt_runtime_status_t status = RVRT_RUNTIME_RUNTIME_ERROR;
        if (codec_status == RVRT_CODEC_STATUS_DONE ||
            (codec_status == RVRT_CODEC_STATUS_BUFFER_FULL &&
             frame_count != 0U)) {
#if !RVRT_DISABLE_INPUT_CFG4
            if (cfg4_left == 0U)
#endif
            {
                RV_DEBUG_LOGI("runtime",
                              "input chunk encoded frames=%u status=%u",
                              (unsigned)frame_count, (unsigned)codec_status);
            }
#if RVRT_ENABLE_STATS
            const rv_counter_t submit_start = __get_rv_cycle();
#endif
            status =
                rvrt_transport_send_frames(session, workspace, frame_count);
#if RVRT_ENABLE_STATS
            session->stats.input_submit_cycles +=
                __get_rv_cycle() - submit_start;
            if (status == RVRT_RUNTIME_OK) {
                session->stats.input_frames += frame_count;
            }
#endif
        }
        if (status != RVRT_RUNTIME_OK) {
#if !RVRT_DISABLE_INPUT_CFG4
            /* A later frame could be consumed as the rest of the packet. */
            if (cfg4_left != 0U && cfg4_left != plan.frame_count) {
                session->faulted = true;
            }
#endif
            return status;
        }
        if (codec_status == RVRT_CODEC_STATUS_DONE) {
            return RVRT_RUNTIME_OK;
        }
#if !RVRT_DISABLE_INPUT_CFG4
        if (cfg4_left != 0U) {
            cfg4_left -= frame_count;
        }
#endif
    }
}
