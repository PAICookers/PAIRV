#ifndef RVRT_RUNTIME_TRANSPORT_IO_INTERNAL_H
#define RVRT_RUNTIME_TRANSPORT_IO_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "transport_internal.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Encode and send one mapped input timestep in bounded chunks.
 *
 * Uses a verified layout for CFG4 when it reduces the input word count.
 * Otherwise uses sparse WORK1. The caller controls SRAM use through
 * workspace_capacity.
 *
 * @param session Initialized session used to send encoded frames; its current
 * RX barrier must not be active.
 * @param mapping Borrowed input mapping describing each tensor element's work
 * frame destination and encoding.
 * @param layout Verified CFG4 layout or NULL to use WORK1.
 * @param timestep Application timestep encoded into generated work frames.
 * @param input Contiguous input tensor bytes read according to mapping element
 * indices.
 * @param input_size Number of readable bytes in input, in bytes.
 * @param workspace Caller-owned storage reused for each encoded frame chunk.
 * @param workspace_capacity Number of rvrt_frame_t entries in workspace, not
 *        bytes; must be nonzero.
 * @return RVRT_RUNTIME_OK after the complete mapping has been sent.
 * @return RVRT_RUNTIME_RUNTIME_ERROR for invalid arguments, invalid workspace
 * capacity, or an input encoding failure.
 * @return RVRT_RUNTIME_FAULTED when a previous barrier failed.
 * @return Any other status returned by rvrt_transport_send_frames().
 *
 * @note An error after partial CFG4 submission faults the transport.
 */
rvrt_runtime_status_t rvrt_transport_send_input_timestep(
    rvrt_transport_t *session,
    const rvrt_artifact_input_mapping_view_t *mapping,
    const rvrt_cfg4_input_layout_t *layout, uint32_t timestep,
    const uint8_t *input, size_t input_size, rvrt_frame_t *workspace,
    uint32_t workspace_capacity);

#ifdef __cplusplus
}
#endif

#endif /* RVRT_RUNTIME_TRANSPORT_IO_INTERNAL_H */
