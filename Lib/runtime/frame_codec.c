#include "frame_codec.h"
#include "debug.h"
#include "frame_codec_internal.h"
#include <stddef.h>
#include <string.h>

#define FC_LOG_TAG "rvrt"

#define FC_WORD_BITS 32U
#define FC_U32_MASK 0xFFFFFFFFULL

#define FC_HDR_OFF 60U
#define FC_HDR_MASK 0xFU
#define FC_HDR_WORK 8U
#define FC_HDR_SYNC 12U
#define FC_HDR_INIT 13U

#define FC_SIGN6_MIN (-31)
#define FC_SIGN6_MAX 31
#define FC_SIGN6_BIT 0x20U
#define FC_SIGN6_MASK 0x3FU

#define FC_DST_XY_OFF 54U
#define FC_DST_X_OFF 48U
#define FC_DST_Y_OFF 42U
#define FC_COPY_XY_OFF 36U
#define FC_COPY_X_OFF 30U
#define FC_COPY_Y_OFF 24U

#define FC_CTRL_PAYLOAD_MASK 0xFFFFFFU

#define FC_WF_TS_BITS 8U
#define FC_WF_TS_MASK 0xFFU
#define FC_WF_TS_HI_OFF 60U
#define FC_WF_TS_HI_MASK 0x1U
#define FC_WF_TS_LO_BITS 7U

#define FC_DTYPE_UINT1 1U
#define FC_DTYPE_INT1 2U
#define FC_DTYPE_UINT2 3U
#define FC_DTYPE_INT2 4U
#define FC_DTYPE_UINT4 5U
#define FC_DTYPE_INT4 6U
#define FC_DTYPE_UINT8 7U
#define FC_DTYPE_INT8 8U

#define FC_VOLT_GROUP_SIZE_SHIFT 3U
#define FC_VOLT_GROUP_PITCH_SHIFT 5U

typedef struct dtype_info {
    uint8_t bits;
    bool is_signed;
} dtype_info_t;

static const dtype_info_t k_dtype_info[] = {
    [FC_DTYPE_UINT1] = {1U, false}, [FC_DTYPE_INT1] = {1U, true},
    [FC_DTYPE_UINT2] = {2U, false}, [FC_DTYPE_INT2] = {2U, true},
    [FC_DTYPE_UINT4] = {4U, false}, [FC_DTYPE_INT4] = {4U, true},
    [FC_DTYPE_UINT8] = {8U, false}, [FC_DTYPE_INT8] = {8U, true},
};

/** @brief Collapse artifact-reader failures into the codec status domain. */
static rvrt_codec_status_t
codec_status_from_artifact(rvrt_artifact_status_t status)
{
    if (status == RVRT_ARTIFACT_OK) {
        return RVRT_CODEC_STATUS_OK;
    }
    if (status == RVRT_ARTIFACT_NULL_ARGUMENT) {
        return RVRT_CODEC_STATUS_NULL_ARGUMENT;
    }
    if (status == RVRT_ARTIFACT_OUT_OF_RANGE) {
        return RVRT_CODEC_STATUS_OUT_OF_RANGE;
    }
    return RVRT_CODEC_STATUS_ARTIFACT_ERROR;
}

static uint64_t pack_field(uint32_t value, uint32_t offset, uint32_t mask)
{
    return ((uint64_t)(value & mask)) << offset;
}

static void frame_from_u64(uint64_t value, rvrt_frame_t *frame)
{
    frame->high = (uint32_t)(value >> FC_WORD_BITS);
    frame->low = (uint32_t)(value & FC_U32_MASK);
}

static bool sign_magnitude6(int32_t value, uint32_t *encoded)
{
    if ((encoded == NULL) || (value < FC_SIGN6_MIN) || (value > FC_SIGN6_MAX)) {
        return false;
    }

    if (value < 0) {
        *encoded = FC_SIGN6_BIT | (uint32_t)(-value);
    } else {
        *encoded = (uint32_t)value;
    }
    return true;
}

static bool pack_zxy(const rvrt_artifact_core_offset_t *offset,
                     uint64_t *packed)
{
    uint32_t xy = 0U;
    uint32_t x = 0U;
    uint32_t y = 0U;
    if ((offset == NULL) || (packed == NULL) ||
        !sign_magnitude6(offset->xy, &xy) || !sign_magnitude6(offset->x, &x) ||
        !sign_magnitude6(offset->y, &y)) {
        return false;
    }

    *packed = pack_field(xy, FC_DST_XY_OFF, FC_SIGN6_MASK) |
              pack_field(x, FC_DST_X_OFF, FC_SIGN6_MASK) |
              pack_field(y, FC_DST_Y_OFF, FC_SIGN6_MASK);
    return true;
}

static bool pack_copy(const rvrt_artifact_copy_count_t *copy, uint64_t *packed)
{
    uint32_t xy = 0U;
    uint32_t x = 0U;
    uint32_t y = 0U;
    if ((copy == NULL) || (packed == NULL) || !sign_magnitude6(copy->xy, &xy) ||
        !sign_magnitude6(copy->x, &x) || !sign_magnitude6(copy->y, &y)) {
        return false;
    }

    *packed = pack_field(xy, FC_COPY_XY_OFF, FC_SIGN6_MASK) |
              pack_field(x, FC_COPY_X_OFF, FC_SIGN6_MASK) |
              pack_field(y, FC_COPY_Y_OFF, FC_SIGN6_MASK);
    return true;
}

static rvrt_codec_status_t frame_dest(uint32_t header,
                                      const rvrt_artifact_core_offset_t *offset,
                                      const rvrt_artifact_copy_count_t *copy,
                                      uint64_t *dest)
{
    uint64_t packed_offset = 0U;
    uint64_t packed_copy = 0U;
    if ((dest == NULL) || !pack_zxy(offset, &packed_offset) ||
        !pack_copy(copy, &packed_copy)) {
        return RVRT_CODEC_STATUS_BAD_VALUE;
    }

    *dest = pack_field(header, FC_HDR_OFF, FC_HDR_MASK) | packed_offset |
            packed_copy;
    return RVRT_CODEC_STATUS_OK;
}

/**
 * @brief Build a PAICORE control frame addressed to an artifact thread root.
 *
 * payload occupies the low 24 bits; callers must use a control header value.
 */
static rvrt_codec_status_t
build_control_frame(const rvrt_artifact_view_t *artifact, uint32_t thread_index,
                    uint32_t header, uint32_t payload, rvrt_frame_t *frame)
{
    if ((artifact == NULL) || (frame == NULL)) {
        return RVRT_CODEC_STATUS_NULL_ARGUMENT;
    }
    if (payload > FC_CTRL_PAYLOAD_MASK) {
        return RVRT_CODEC_STATUS_BAD_VALUE;
    }

    rvrt_artifact_core_offset_t root = {0};
    rvrt_artifact_copy_count_t copy = {0};
    rvrt_artifact_status_t artifact_status =
        rvrt_artifact_thread_root_core_offset(artifact, thread_index, &root);
    rvrt_codec_status_t status = codec_status_from_artifact(artifact_status);
    if (status != RVRT_CODEC_STATUS_OK) {
        return status;
    }

    uint64_t dest = 0U;
    status = frame_dest(header, &root, &copy, &dest);
    if (status != RVRT_CODEC_STATUS_OK) {
        return status;
    }

    frame_from_u64(dest | (uint64_t)payload, frame);
    return RVRT_CODEC_STATUS_OK;
}

static bool dtype_bits(uint32_t dtype, uint32_t *bits, bool *is_signed)
{
    if ((bits == NULL) || (is_signed == NULL)) {
        return false;
    }

    if (dtype >= (sizeof(k_dtype_info) / sizeof(k_dtype_info[0]))) {
        return false;
    }

    const dtype_info_t info = k_dtype_info[dtype];
    if (info.bits == 0U) {
        return false;
    }

    *bits = (uint32_t)info.bits;
    *is_signed = info.is_signed;
    return true;
}

static uint32_t bit_mask(uint32_t bits) { return (1U << bits) - 1U; }

static bool encode_payload(uint8_t raw_value, uint32_t bits, bool is_signed,
                           uint8_t *payload)
{
    if (payload == NULL) {
        return false;
    }

    const uint32_t mask = bit_mask(bits);
    if (!is_signed) {
        if (((uint32_t)raw_value & ~mask) != 0U) {
            return false;
        }
        *payload = raw_value;
        return true;
    }

    const int32_t value = ((raw_value & 0x80U) != 0U)
                              ? (int32_t)raw_value - 0x100
                              : (int32_t)raw_value;
    const int32_t extent = (int32_t)(1U << (bits - 1U));
    if ((value < -extent) || (value >= extent)) {
        return false;
    }
    *payload = (uint8_t)((uint32_t)value & mask);
    return true;
}

static uint8_t decode_payload(uint32_t payload, uint32_t bits, bool is_signed)
{
    const uint32_t mask = bit_mask(bits);
    uint32_t value = payload & mask;
    if (is_signed && ((value & (1U << (bits - 1U))) != 0U)) {
        value |= ~mask;
    }
    return (uint8_t)value;
}

/**
 * @brief Decode a received work frame's timestep and flat axon-bit address.
 *
 * The returned frame timestep is the logical output timestep after removing
 * target-LCN address bits. STREAM output timestamps are not offset by artifact
 * pipeline latency; that latency only determines completion synchronization.
 */
static rvrt_codec_status_t output_address_for_work_frame(
    const rvrt_artifact_output_mapping_view_t *view, const rvrt_frame_t *frame,
    uint32_t *frame_timestep_out, uint32_t *axon_bit_idx)
{
    const rvrt_codec_status_t status = rvrt_output_frame_address(
        view, frame, frame_timestep_out, axon_bit_idx);
    if (status == RVRT_CODEC_STATUS_UNSUPPORTED) {
        RV_DEBUG_LOGW(FC_LOG_TAG, "unsupported output target_lcn=%u",
                      (unsigned)view->target_lcn);
    }
    return status;
}

/**
 * @brief Encode one nonzero input entry as an offline work-type-1 frame.
 *
 * target_lcn reserves low timestamp bits for tick_relative. The application
 * timestep therefore wraps to the remaining timestamp width before packing.
 */
static rvrt_codec_status_t
build_work1_frame(const rvrt_artifact_input_entry_t *entry, uint32_t timestep,
                  uint8_t payload, rvrt_frame_t *frame)
{
    if ((entry == NULL) || (frame == NULL)) {
        return RVRT_CODEC_STATUS_NULL_ARGUMENT;
    }
    if ((entry->target_lcn > RVRT_WF_TARGET_LCN_MAX) ||
        (entry->addr_axon > RVRT_WF_AX_MASK)) {
        return RVRT_CODEC_STATUS_BAD_VALUE;
    }

    uint64_t dest = 0U;
    rvrt_codec_status_t status =
        frame_dest(FC_HDR_WORK, &entry->core_offset, &entry->copy_count, &dest);
    if (status != RVRT_CODEC_STATUS_OK) {
        return status;
    }

    const uint32_t tick_limit = 1U << entry->target_lcn;
    if (entry->tick_relative >= tick_limit) {
        return RVRT_CODEC_STATUS_BAD_VALUE;
    }

    const uint32_t timestep_capacity = 1U
                                       << (FC_WF_TS_BITS - entry->target_lcn);
    const uint32_t wrapped_timestep = timestep % timestep_capacity;
    const uint32_t resolved_timestep =
        (wrapped_timestep << entry->target_lcn) + entry->tick_relative;
    if (resolved_timestep > FC_WF_TS_MASK) {
        return RVRT_CODEC_STATUS_BAD_VALUE;
    }

    const uint64_t frame_addr =
        pack_field(resolved_timestep >> FC_WF_TS_LO_BITS, FC_WF_TS_HI_OFF,
                   FC_WF_TS_HI_MASK) |
        pack_field(resolved_timestep, RVRT_WF_TS_LO_OFFSET,
                   RVRT_WF_TS_LO_MASK) |
        pack_field(entry->addr_axon, RVRT_WF_AX_OFFSET, RVRT_WF_AX_MASK);

    frame_from_u64(dest | frame_addr | (uint64_t)payload, frame);
    return RVRT_CODEC_STATUS_OK;
}

/** @brief Return true when frame is a work-frame type 1 DATA frame. */
static inline bool rvrt_frame_is_work_type1(const rvrt_frame_t *frame)
{
    return rvrt_frame_is_work(frame) &&
           (((frame->high >> RVRT_FRAME_WORK_KIND_OFFSET) & 0x1U) ==
            RVRT_FRAME_WORK_KIND_DATA);
}

/** @brief Return true when frame is a work-frame type 2 VOLTAGE frame. */
static inline bool rvrt_frame_is_work_type2(const rvrt_frame_t *frame)
{
    return rvrt_frame_is_work(frame) &&
           (((frame->high >> RVRT_FRAME_WORK_KIND_OFFSET) & 0x1U) ==
            RVRT_FRAME_WORK_KIND_VOLTAGE);
}

rvrt_codec_status_t rvrt_build_init_frame(const rvrt_artifact_view_t *artifact,
                                          uint32_t thread_index,
                                          rvrt_frame_t *frame)
{
    return build_control_frame(artifact, thread_index, FC_HDR_INIT, 0U, frame);
}

rvrt_codec_status_t
rvrt_build_sync_payload_frame(const rvrt_artifact_view_t *artifact,
                              uint32_t thread_index, uint32_t sync_payload,
                              rvrt_frame_t *frame)
{
    return build_control_frame(artifact, thread_index, FC_HDR_SYNC,
                               sync_payload, frame);
}

void rvrt_input_cursor_init(rvrt_input_cursor_t *cursor, uint32_t timestep)
{
    if (cursor == NULL) {
        return;
    }

    cursor->entry_index = 0U;
    cursor->timestep = timestep;
}

rvrt_codec_status_t
rvrt_encode_input_chunk(const rvrt_artifact_input_mapping_view_t *view,
                        rvrt_input_cursor_t *cursor, const uint8_t *input,
                        size_t input_size, rvrt_frame_t *frames,
                        uint32_t frame_capacity, uint32_t *frame_count)
{
    if ((view == NULL) || (view->entries == NULL) || (cursor == NULL) ||
        (input == NULL) || (frames == NULL) || (frame_count == NULL)) {
        return RVRT_CODEC_STATUS_NULL_ARGUMENT;
    }
    if (frame_capacity == 0U) {
        RV_DEBUG_LOGW(FC_LOG_TAG, "input frame capacity is zero");
        return RVRT_CODEC_STATUS_BAD_VALUE;
    }

    *frame_count = 0U;

    while (cursor->entry_index < view->entry_count) {
        rvrt_artifact_input_entry_t entry = {0};
        const rvrt_artifact_status_t artifact_status =
            rvrt_artifact_input_mapping_entry(view, cursor->entry_index,
                                              &entry);
        rvrt_codec_status_t status =
            codec_status_from_artifact(artifact_status);
        if (status != RVRT_CODEC_STATUS_OK) {
            return status;
        }

        uint32_t entry_bits = 0U;
        bool is_signed = false;
        if (!dtype_bits(entry.dtype, &entry_bits, &is_signed) ||
            (entry_bits != view->bit_width)) {
            RV_DEBUG_LOGW(FC_LOG_TAG, "unsupported input dtype=%u bit_width=%u",
                          (unsigned)entry.dtype, (unsigned)view->bit_width);
            return RVRT_CODEC_STATUS_UNSUPPORTED;
        }
        if (entry.elem_idx >= input_size) {
            return RVRT_CODEC_STATUS_OUT_OF_RANGE;
        }

        uint8_t payload = 0U;
        if (!encode_payload(input[entry.elem_idx], entry_bits, is_signed,
                            &payload)) {
            RV_DEBUG_LOGW(FC_LOG_TAG, "input payload out of range");
            return RVRT_CODEC_STATUS_BAD_VALUE;
        }

        cursor->entry_index++;
        if (payload == 0U) {
            continue;
        }
        if (*frame_count >= frame_capacity) {
            cursor->entry_index--;
            return RVRT_CODEC_STATUS_BUFFER_FULL;
        }

        status = build_work1_frame(&entry, cursor->timestep, payload,
                                   &frames[*frame_count]);
        if (status != RVRT_CODEC_STATUS_OK) {
            return status;
        }
        (*frame_count)++;
    }

    return RVRT_CODEC_STATUS_DONE;
}

#if !RVRT_DISABLE_INPUT_CFG4

#define FC_HDR_CFG4 3U
#define FC_CFG_ROW_OFFSET 14U
#define FC_CFG_PACKAGE_COUNT_MASK 0x3FFFU
#define FC_CFG_COPY_MASK 0x3FFFFU
#define FC_CFG_ROW_WORDS 8U
#define FC_CFG_WORD_BITS 64U
#define FC_CFG_ROW_BITS (FC_CFG_ROW_WORDS * FC_CFG_WORD_BITS)

static int32_t cfg_route_component(uint64_t header, uint32_t offset)
{
    const uint32_t field = (uint32_t)(header >> offset) & FC_SIGN6_MASK;
    const int32_t magnitude = (int32_t)(field & (FC_SIGN6_BIT - 1U));
    return (field & FC_SIGN6_BIT) != 0U ? -magnitude : magnitude;
}

static void intersect_cfg_copies(int32_t displacement, int32_t copies,
                                 int32_t *lower, int32_t *upper)
{
    const int32_t first = displacement - (copies > 0 ? copies : 0);
    const int32_t last = displacement - (copies < 0 ? copies : 0);
    if (first > *lower) {
        *lower = first;
    }
    if (last < *upper) {
        *upper = last;
    }
}

/* A diagonal copy shifts both coordinates. Intersect its range with
 * the diagonal offsets that can reach each coordinate through X/Y copies. */
static bool cfg_can_reach(uint64_t header, int32_t target_x, int32_t target_y)
{
    const int32_t diagonal = cfg_route_component(header, FC_DST_XY_OFF);
    const int32_t copy_diagonal = cfg_route_component(header, FC_COPY_XY_OFF);
    int32_t lower = copy_diagonal < 0 ? copy_diagonal : 0;
    int32_t upper = copy_diagonal > 0 ? copy_diagonal : 0;
    intersect_cfg_copies(
        target_x - diagonal - cfg_route_component(header, FC_DST_X_OFF),
        cfg_route_component(header, FC_COPY_X_OFF), &lower, &upper);
    intersect_cfg_copies(
        target_y - diagonal - cfg_route_component(header, FC_DST_Y_OFF),
        cfg_route_component(header, FC_COPY_Y_OFF), &lower, &upper);
    return lower <= upper;
}

static bool cfg4_has_offline_core(const rvrt_artifact_view_t *artifact,
                                  const rvrt_artifact_input_entry_t *first,
                                  uint32_t route_high, uint32_t bit_width,
                                  bool is_signed)
{
    uint32_t count = 0U;
    if (rvrt_artifact_config_word_count(artifact, &count) != RVRT_ARTIFACT_OK ||
        count % 2U != 0U) {
        return false;
    }
    count /= 2U;
    bool found = false;
    for (uint32_t i = 0U; i < count;) {
        uint32_t high = 0U;
        uint32_t low = 0U;
        if (rvrt_artifact_config_frame_words(artifact, i++, &high, &low) !=
            RVRT_ARTIFACT_OK) {
            return false;
        }
        const uint32_t kind = high >> (FC_HDR_OFF - FC_WORD_BITS);
        const uint32_t payload_count = low & FC_CFG_PACKAGE_COUNT_MASK;
        if (kind > FC_HDR_CFG4 || payload_count == 0U ||
            payload_count > count - i) {
            return false;
        }
        const uint64_t header = ((uint64_t)high << FC_WORD_BITS) | low;
        if (kind == 0U &&
            cfg_can_reach(header, first->core_offset.x, first->core_offset.y)) {
            /* Only a unique complete offline CORE write proves a layout. */
            if (found || high != route_high || low != 3U ||
                rvrt_artifact_config_frame_words(artifact, i, &high, &low) !=
                    RVRT_ARTIFACT_OK) {
                return false;
            }
            const uint64_t core = ((uint64_t)high << FC_WORD_BITS) | low;
            const uint32_t width = 1U << ((core >> 57U) & 3U);
            const bool sign = ((core >> 59U) & 1U) != 0U;
            const uint32_t lcn = (uint32_t)(core >> 47U) & 0xFU;
            const uint32_t skew = (uint32_t)(core >> 27U) & 0xFFFFU;
            if (width != bit_width || sign != is_signed ||
                lcn != first->target_lcn || skew != 0U) {
                return false;
            }
            found = true;
        }
        i += payload_count;
    }
    return found;
}

rvrt_cfg4_input_layout_t
rvrt_locate_cfg4_input(const rvrt_artifact_view_t *artifact,
                       const rvrt_artifact_input_mapping_view_t *view)
{
    const rvrt_cfg4_input_layout_t unsupported = {0};
    rvrt_artifact_input_entry_t first = {0};
    uint32_t width = 0U;
    bool is_signed = false;
    uint64_t route = 0U;
    if (view->entry_count != view->element_count ||
        rvrt_artifact_input_mapping_entry(view, 0U, &first) !=
            RVRT_ARTIFACT_OK ||
        !dtype_bits(first.dtype, &width, &is_signed) ||
        width != view->bit_width || first.target_lcn > RVRT_WF_TARGET_LCN_MAX) {
        return unsupported;
    }

    /* shortcut: CPU-local unicast and a row-aligned input range, extend when
     * additional routes or unaligned mappings have a verified write range. */
    const uint32_t timestep_bits = FC_CFG_ROW_BITS << first.target_lcn;
    const uint32_t first_bit = first.tick_relative * FC_CFG_ROW_BITS;
    if (first.core_offset.xy != 0 || first.core_offset.x < 0 ||
        first.core_offset.x > 8 || first.core_offset.y < 2 ||
        first.core_offset.y > 8 || first.addr_axon != 0U ||
        first.tick_relative >= (1U << first.target_lcn) ||
        view->entry_count > (timestep_bits - first_bit) / width ||
        frame_dest(0U, &first.core_offset, &first.copy_count, &route) !=
            RVRT_CODEC_STATUS_OK ||
        ((route >> FC_COPY_Y_OFF) & FC_CFG_COPY_MASK) != 0U) {
        return unsupported;
    }

    const uint32_t route_high = (uint32_t)(route >> FC_WORD_BITS);
    if (!cfg4_has_offline_core(artifact, &first, route_high, width,
                               is_signed)) {
        return unsupported;
    }
    for (uint32_t index = 0U; index < view->entry_count; ++index) {
        rvrt_artifact_input_entry_t entry = {0};
        const uint32_t bit = first_bit + index * width;
        if (rvrt_artifact_input_mapping_entry(view, index, &entry) !=
                RVRT_ARTIFACT_OK ||
            entry.elem_idx != index || entry.dtype != first.dtype ||
            entry.target_lcn != first.target_lcn ||
            entry.tick_relative != bit / FC_CFG_ROW_BITS ||
            entry.addr_axon != bit % FC_CFG_ROW_BITS ||
            entry.core_offset.xy != first.core_offset.xy ||
            entry.core_offset.x != first.core_offset.x ||
            entry.core_offset.y != first.core_offset.y ||
            entry.copy_count.xy != 0 || entry.copy_count.x != 0 ||
            entry.copy_count.y != 0) {
            return unsupported;
        }
    }

    return (rvrt_cfg4_input_layout_t){
        .header_high =
            (FC_HDR_CFG4 << (FC_HDR_OFF - FC_WORD_BITS)) | route_high,
        .bit_width = (uint8_t)width,
        .target_lcn = (uint8_t)first.target_lcn,
        .first_relative_row = (uint8_t)first.tick_relative,
        .is_signed = is_signed,
    };
}

static uint32_t cfg4_next_span(const rvrt_cfg4_input_plan_t *plan,
                               uint32_t *row, uint32_t *first_word)
{
    while (*row < plan->row_count && plan->row_words[*row] == 0U) {
        ++*row;
    }
    if (*row == plan->row_count) {
        return 0U;
    }
    *first_word = *row * FC_CFG_ROW_WORDS;
    /* Padding one word costs the same as the next packet's header. */
    while (*row + 1U < plan->row_count &&
           plan->row_words[*row] >= FC_CFG_ROW_WORDS - 1U &&
           plan->row_words[*row + 1U] != 0U) {
        ++*row;
    }
    const uint32_t end = *row * FC_CFG_ROW_WORDS + plan->row_words[*row];
    ++*row;
    return end - *first_word;
}

rvrt_codec_status_t rvrt_plan_cfg4_input(const rvrt_cfg4_input_layout_t *layout,
                                         const uint8_t *input,
                                         uint32_t element_count,
                                         rvrt_cfg4_input_plan_t *plan)
{
    const uint32_t lanes = FC_CFG_WORD_BITS / layout->bit_width;
    const uint32_t row_size = FC_CFG_ROW_BITS / layout->bit_width;
    plan->row_count = (element_count + row_size - 1U) / row_size;
    plan->frame_count = 0U;
    uint32_t work_count = 0U;
    uint32_t mapped = 0U;
    for (uint32_t row = 0U; row < plan->row_count; ++row) {
        const uint32_t first = row * row_size;
        mapped = element_count - first;
        if (mapped > row_size) {
            mapped = row_size;
        }
        uint32_t end = 0U;
        for (uint32_t lane = 0U; lane < mapped; ++lane) {
            const uint8_t raw = input[first + lane];
            if (raw == 0U) {
                continue;
            }
            uint8_t payload = 0U;
            if (layout->bit_width < 8U &&
                !encode_payload(raw, layout->bit_width, layout->is_signed,
                                &payload)) {
                return RVRT_CODEC_STATUS_BAD_VALUE;
            }
            ++work_count;
            end = lane + 1U;
        }
        plan->row_words[row] = (uint8_t)((end + lanes - 1U) / lanes);
    }
    if (work_count == 0U) {
        return RVRT_CODEC_STATUS_DONE;
    }
    if (plan->row_words[plan->row_count - 1U] > mapped / lanes) {
        return RVRT_CODEC_STATUS_UNSUPPORTED;
    }

    uint32_t row = 0U;
    uint32_t first_word = 0U;
    uint32_t words = 0U;
    while ((words = cfg4_next_span(plan, &row, &first_word)) != 0U) {
        plan->frame_count += 1U + words;
    }
    return plan->frame_count < work_count ? RVRT_CODEC_STATUS_OK
                                          : RVRT_CODEC_STATUS_UNSUPPORTED;
}

uint32_t rvrt_encode_cfg4_input_chunk(const rvrt_cfg4_input_layout_t *layout,
                                      const rvrt_cfg4_input_plan_t *plan,
                                      rvrt_cfg4_input_cursor_t *cursor,
                                      uint32_t timestep, const uint8_t *input,
                                      rvrt_frame_t *frames, uint32_t capacity)
{
    const uint32_t lanes = FC_CFG_WORD_BITS / layout->bit_width;
    const uint32_t mask = bit_mask(layout->bit_width);
    uint32_t count = 0U;
    while (count < capacity) {
        if (cursor->remaining == 0U) {
            cursor->remaining =
                cfg4_next_span(plan, &cursor->row, &cursor->word);
            if (cursor->remaining == 0U) {
                break;
            }
            const uint32_t row = (timestep << layout->target_lcn) +
                                 layout->first_relative_row +
                                 cursor->word / FC_CFG_ROW_WORDS;
            frames[count++] =
                (rvrt_frame_t){layout->header_high,
                               (row << FC_CFG_ROW_OFFSET) | cursor->remaining};
            continue;
        }
        uint64_t payload = 0U;
        const uint8_t *values = input + cursor->word * lanes;
        for (uint32_t i = 0U; i < lanes; ++i) {
            payload |= (uint64_t)(values[i] & mask) << (i * layout->bit_width);
        }
        frame_from_u64(payload, &frames[count++]);
        ++cursor->word;
        --cursor->remaining;
    }
    return count;
}
#endif

/**
 * @brief Decode one DATA frame into normalized application-timestep storage.
 *
 * timestep_stride is the element count for one application timestep. Frames
 * outside timestep_count and unmapped addresses are valid ignored input.
 */
static rvrt_codec_status_t decode_data_work_frame(
    const rvrt_artifact_output_mapping_view_t *view, const rvrt_frame_t *frame,
    uint32_t entry_bits, bool is_signed, uint32_t timestep_count,
    size_t timestep_stride, uint8_t *output, size_t output_size, bool *written)
{
    *written = false;
    uint32_t frame_timestep = 0U;
    uint32_t axon_bit_idx = 0U;
    rvrt_codec_status_t status = output_address_for_work_frame(
        view, frame, &frame_timestep, &axon_bit_idx);
    if (status != RVRT_CODEC_STATUS_OK) {
        return status;
    }
    if (frame_timestep >= timestep_count) {
        return RVRT_CODEC_STATUS_OK;
    }

    rvrt_artifact_output_entry_t entry = {0};
    bool found = false;
    const rvrt_artifact_status_t artifact_status =
        rvrt_artifact_output_mapping_find(view, axon_bit_idx, &entry, &found);
    status = codec_status_from_artifact(artifact_status);
    if (status != RVRT_CODEC_STATUS_OK) {
        return status;
    }
    if (!found) {
        return RVRT_CODEC_STATUS_OK;
    }
    if ((timestep_stride == 0U) || (entry.elem_idx >= timestep_stride) ||
        ((size_t)frame_timestep >
         (SIZE_MAX - entry.elem_idx) / timestep_stride)) {
        return RVRT_CODEC_STATUS_OUT_OF_RANGE;
    }

    const uint32_t payload = frame->low & RVRT_WF_PAYLOAD_MASK;
    if (!is_signed && ((payload & ~bit_mask(entry_bits)) != 0U)) {
        return RVRT_CODEC_STATUS_OK;
    }

    const size_t output_index =
        (size_t)frame_timestep * timestep_stride + entry.elem_idx;
    if (output_index >= output_size) {
        return RVRT_CODEC_STATUS_OUT_OF_RANGE;
    }
    output[output_index] = decode_payload(payload, entry_bits, is_signed);
    *written = true;
    return RVRT_CODEC_STATUS_OK;
}

rvrt_codec_status_t
rvrt_decode_output_frame(const rvrt_artifact_output_mapping_view_t *view,
                         const rvrt_frame_t *frame, uint8_t *output,
                         size_t output_size, bool *written)
{
    if ((view == NULL) || (view->entries == NULL) || (frame == NULL) ||
        (output == NULL) || (written == NULL)) {
        return RVRT_CODEC_STATUS_NULL_ARGUMENT;
    }

    *written = false;
    if (!rvrt_frame_is_work_type1(frame)) {
        return RVRT_CODEC_STATUS_OK;
    }
    if (view->kind != RVRT_OUTPUT_DATA) {
        RV_DEBUG_LOGW(FC_LOG_TAG, "unsupported output kind=%u",
                      (unsigned)view->kind);
        return RVRT_CODEC_STATUS_UNSUPPORTED;
    }

    uint32_t entry_bits = 0U;
    bool is_signed = false;
    if (!dtype_bits(view->dtype, &entry_bits, &is_signed)) {
        RV_DEBUG_LOGW(FC_LOG_TAG, "unsupported output dtype=%u",
                      (unsigned)view->dtype);
        return RVRT_CODEC_STATUS_UNSUPPORTED;
    }
    return decode_data_work_frame(view, frame, entry_bits, is_signed, 1U,
                                  output_size, output, output_size, written);
}

rvrt_codec_status_t
rvrt_decode_output_frames(const rvrt_artifact_output_mapping_view_t *view,
                          const rvrt_artifact_runtime_t *runtime,
                          const rvrt_frame_t *frames, uint32_t frame_count,
                          uint8_t *output, size_t output_size)
{
    if ((view == NULL) || (view->entries == NULL) || (runtime == NULL) ||
        (output == NULL) || ((frames == NULL) && (frame_count != 0U))) {
        return RVRT_CODEC_STATUS_NULL_ARGUMENT;
    }
    if ((view->kind != RVRT_OUTPUT_DATA) ||
        (runtime->output_time_encoding != RVRT_OUTPUT_TIME_ENCODING_STREAM)) {
        return RVRT_CODEC_STATUS_UNSUPPORTED;
    }
    if ((runtime->timesteps == 0U) || (runtime->pipeline_latency == 0U) ||
        (runtime->timesteps > UINT32_MAX - runtime->pipeline_latency + 1U) ||
        (runtime->completion_sync_timestep !=
         runtime->pipeline_latency + runtime->timesteps - 1U)) {
        return RVRT_CODEC_STATUS_BAD_VALUE;
    }
    if ((view->element_count == 0U) ||
        (view->element_count > SIZE_MAX / runtime->timesteps)) {
        return RVRT_CODEC_STATUS_OUT_OF_RANGE;
    }

    uint32_t entry_bits = 0U;
    bool is_signed = false;
    if (!dtype_bits(view->dtype, &entry_bits, &is_signed)) {
        return RVRT_CODEC_STATUS_UNSUPPORTED;
    }

    const size_t required = (size_t)runtime->timesteps * view->element_count;
    if (output_size < required) {
        return RVRT_CODEC_STATUS_OUT_OF_RANGE;
    }
    memset(output, 0, required);
    return rvrt_decode_output_frames_incremental(
        view, frames, frame_count, runtime->timesteps, output, output_size,
        view->element_count, NULL, 0U);
}

static rvrt_codec_status_t decode_voltage_work_frame(
    const rvrt_artifact_output_mapping_view_t *view, const rvrt_frame_t *frame,
    uint32_t total_timesteps, int32_t *output, size_t output_count,
    size_t output_stride_elements, rvrt_voltage_decode_state_t *state,
    uint32_t state_count, bool *written)
{
    if ((view == NULL) || (view->entries == NULL) || (frame == NULL) ||
        (output == NULL) || (state == NULL) || (written == NULL)) {
        return RVRT_CODEC_STATUS_NULL_ARGUMENT;
    }

    *written = false;
    if (!rvrt_frame_is_work_type2(frame)) {
        return RVRT_CODEC_STATUS_OK;
    }

    if (view->kind != RVRT_OUTPUT_VOLTAGE) {
        RV_DEBUG_LOGW(FC_LOG_TAG, "unsupported voltage output kind=%u",
                      (unsigned)view->kind);
        return RVRT_CODEC_STATUS_UNSUPPORTED;
    }
    if (view->dtype != RVRT_DTYPE_VOLTAGE_INT32) {
        RV_DEBUG_LOGW(FC_LOG_TAG, "unsupported voltage output dtype=%u",
                      (unsigned)view->dtype);
        return RVRT_CODEC_STATUS_UNSUPPORTED;
    }

    uint32_t frame_timestep = 0U;
    uint32_t axon_bit_idx = 0U;
    rvrt_codec_status_t status = output_address_for_work_frame(
        view, frame, &frame_timestep, &axon_bit_idx);
    if (status != RVRT_CODEC_STATUS_OK) {
        return status;
    }
    const uint32_t lane = (axon_bit_idx >> 3U) & (RVRT_VOLT_LANE_COUNT - 1U);
    const uint32_t base = axon_bit_idx - lane * RVRT_VOLT_LANE_BITS;
    rvrt_artifact_output_entry_t entry = {0};
    bool found = false;
    const rvrt_artifact_status_t artifact_status =
        rvrt_artifact_output_mapping_find(view, base, &entry, &found);
    status = codec_status_from_artifact(artifact_status);
    if (status != RVRT_CODEC_STATUS_OK) {
        return status;
    }
    if (!found) {
        return RVRT_CODEC_STATUS_OK;
    }
    if (frame_timestep >= total_timesteps) {
        return RVRT_CODEC_STATUS_OK;
    }
    if ((view->element_count == 0U) || (output_stride_elements == 0U) ||
        (entry.elem_idx >= output_stride_elements) ||
        ((size_t)frame_timestep >
         (SIZE_MAX - entry.elem_idx) / output_stride_elements) ||
        ((size_t)frame_timestep >
         (SIZE_MAX - entry.elem_idx) / view->element_count)) {
        return RVRT_CODEC_STATUS_OUT_OF_RANGE;
    }

    const size_t output_index =
        (size_t)frame_timestep * output_stride_elements + entry.elem_idx;
    const size_t state_index =
        (size_t)frame_timestep * view->element_count + entry.elem_idx;
    if ((output_index >= output_count) || (state_index >= state_count)) {
        return RVRT_CODEC_STATUS_OUT_OF_RANGE;
    }

    return rvrt_store_voltage_lane(
        output, output_index, output_count, state, state_index, state_count,
        lane, (uint8_t)(frame->low & RVRT_WF_PAYLOAD_MASK), written);
}

rvrt_codec_status_t rvrt_decode_voltage_frame(
    const rvrt_artifact_output_mapping_view_t *view, const rvrt_frame_t *frame,
    int32_t *output, uint32_t output_count, rvrt_voltage_decode_state_t *state,
    uint32_t state_count, bool *written)
{
    return decode_voltage_work_frame(view, frame, 1U, output, output_count,
                                     output_count, state, state_count, written);
}

rvrt_codec_status_t
rvrt_output_fast_layout(const rvrt_artifact_output_mapping_view_t *view,
                        bool *data, bool *voltage)
{
    if ((view == NULL) || (view->entries == NULL) || (data == NULL) ||
        (voltage == NULL)) {
        return RVRT_CODEC_STATUS_NULL_ARGUMENT;
    }
    *data = false;
    *voltage = false;
    const bool is_data =
        (view->kind == RVRT_OUTPUT_DATA) && (view->dtype == FC_DTYPE_UINT1);
    const bool is_voltage = (view->kind == RVRT_OUTPUT_VOLTAGE) &&
                            (view->dtype == RVRT_DTYPE_VOLTAGE_INT32);
    if ((!is_data && !is_voltage) ||
        (view->entry_count != view->element_count) ||
        (view->element_count == 0U)) {
        return RVRT_CODEC_STATUS_OK;
    }
    for (uint32_t element = 0U; element < view->element_count; ++element) {
        rvrt_artifact_output_entry_t entry = {0};
        bool found = false;
        const uint32_t expected_axon =
            is_voltage ? ((element >> FC_VOLT_GROUP_SIZE_SHIFT)
                          << FC_VOLT_GROUP_PITCH_SHIFT) |
                             (element & ((1U << FC_VOLT_GROUP_SIZE_SHIFT) - 1U))
                       : element;
        const rvrt_artifact_status_t status = rvrt_artifact_output_mapping_find(
            view, expected_axon, &entry, &found);
        if (status != RVRT_ARTIFACT_OK) {
            return codec_status_from_artifact(status);
        }
        if (!found || (entry.elem_idx != element)) {
            return RVRT_CODEC_STATUS_OK;
        }
    }
    *data = is_data;
    *voltage = is_voltage;
    return RVRT_CODEC_STATUS_OK;
}

rvrt_codec_status_t rvrt_decode_output_fast_frame(
    const rvrt_artifact_output_mapping_view_t *view, const rvrt_frame_t *frame,
    uint32_t total_timesteps, uint8_t *output, size_t output_size,
    size_t output_stride, rvrt_voltage_decode_state_t *voltage_state,
    uint32_t voltage_state_capacity)
{
    if ((view == NULL) || (frame == NULL) || (output == NULL) ||
        (output_stride == 0U)) {
        return RVRT_CODEC_STATUS_NULL_ARGUMENT;
    }
    const uint32_t kind = (view->kind == RVRT_OUTPUT_DATA)
                              ? RVRT_FRAME_WORK_KIND_DATA
                              : RVRT_FRAME_WORK_KIND_VOLTAGE;
    uint32_t timestep = 0U;
    uint32_t axon = 0U;
    if (!rvrt_frame_is_work(frame) ||
        (((frame->high >> RVRT_FRAME_WORK_KIND_OFFSET) & 1U) != kind) ||
        (rvrt_output_frame_address(view, frame, &timestep, &axon) !=
         RVRT_CODEC_STATUS_OK) ||
        (timestep >= total_timesteps)) {
        return RVRT_CODEC_STATUS_OK;
    }
    if (view->kind == RVRT_OUTPUT_DATA) {
        const uint32_t payload = frame->low & RVRT_WF_PAYLOAD_MASK;
        if ((axon >= view->element_count) || ((payload & ~1U) != 0U)) {
            return RVRT_CODEC_STATUS_OK;
        }
        const size_t index = (size_t)timestep * output_stride + axon;
        if (index >= output_size) {
            return RVRT_CODEC_STATUS_OUT_OF_RANGE;
        }
        output[index] = (uint8_t)payload;
        return RVRT_CODEC_STATUS_OK;
    }

    /* Four byte lanes per group of eight elements: base=group*32+element%8.
     * The verified formula avoids FlatBuffer searches and division in IRQ. */
    const uint32_t element =
        ((axon >> FC_VOLT_GROUP_PITCH_SHIFT) << FC_VOLT_GROUP_SIZE_SHIFT) |
        (axon & ((1U << FC_VOLT_GROUP_SIZE_SHIFT) - 1U));
    const uint32_t lane =
        (axon >> FC_VOLT_GROUP_SIZE_SHIFT) & (RVRT_VOLT_LANE_COUNT - 1U);
    if (element >= view->element_count) {
        return RVRT_CODEC_STATUS_OK;
    }
    const size_t stride = output_stride / sizeof(int32_t);
    if ((voltage_state == NULL) || (stride == 0U) ||
        ((output_stride % sizeof(int32_t)) != 0U)) {
        return RVRT_CODEC_STATUS_OUT_OF_RANGE;
    }
    return rvrt_store_voltage_lane(
        (int32_t *)(void *)output, (size_t)timestep * stride + element,
        output_size / sizeof(int32_t), voltage_state,
        (size_t)timestep * view->element_count + element,
        voltage_state_capacity, lane,
        (uint8_t)(frame->low & RVRT_WF_PAYLOAD_MASK), NULL);
}

rvrt_codec_status_t rvrt_decode_output_frames_incremental(
    const rvrt_artifact_output_mapping_view_t *view, const rvrt_frame_t *frames,
    uint32_t frame_count, uint32_t total_timesteps, uint8_t *output,
    size_t output_size, size_t output_stride,
    rvrt_voltage_decode_state_t *voltage_state, uint32_t voltage_state_capacity)
{
    if ((view == NULL) || (view->entries == NULL) || (output == NULL) ||
        ((frames == NULL) && (frame_count != 0U)) || (total_timesteps == 0U)) {
        return RVRT_CODEC_STATUS_NULL_ARGUMENT;
    }

    if (view->kind == RVRT_OUTPUT_DATA) {
        uint32_t entry_bits = 0U;
        bool is_signed = false;
        if (!dtype_bits(view->dtype, &entry_bits, &is_signed)) {
            return RVRT_CODEC_STATUS_UNSUPPORTED;
        }
        for (uint32_t i = 0U; i < frame_count; ++i) {
            const rvrt_frame_t *const frame = &frames[i];
            if (!rvrt_frame_is_work_type1(frame)) {
                continue;
            }
            bool written = false;
            const rvrt_codec_status_t status = decode_data_work_frame(
                view, frame, entry_bits, is_signed, total_timesteps,
                output_stride, output, output_size, &written);
            if (status != RVRT_CODEC_STATUS_OK) {
                return status;
            }
        }
        return RVRT_CODEC_STATUS_OK;
    }

    if ((view->kind != RVRT_OUTPUT_VOLTAGE) ||
        ((output_size % sizeof(int32_t)) != 0U) ||
        ((output_stride % sizeof(int32_t)) != 0U) || (voltage_state == NULL)) {
        return RVRT_CODEC_STATUS_UNSUPPORTED;
    }

    const size_t output_count = output_size / sizeof(int32_t);
    const size_t output_stride_elements = output_stride / sizeof(int32_t);
    for (uint32_t i = 0U; i < frame_count; ++i) {
        bool written = false;
        const rvrt_codec_status_t status = decode_voltage_work_frame(
            view, &frames[i], total_timesteps, (int32_t *)(void *)output,
            output_count, output_stride_elements, voltage_state,
            voltage_state_capacity, &written);
        if (status != RVRT_CODEC_STATUS_OK) {
            return status;
        }
    }
    return RVRT_CODEC_STATUS_OK;
}

const char *rvrt_codec_status_string(rvrt_codec_status_t status)
{
    switch (status) {
        case RVRT_CODEC_STATUS_OK:
            return "ok";
        case RVRT_CODEC_STATUS_DONE:
            return "done";
        case RVRT_CODEC_STATUS_BUFFER_FULL:
            return "buffer full";
        case RVRT_CODEC_STATUS_NULL_ARGUMENT:
            return "null argument";
        case RVRT_CODEC_STATUS_ARTIFACT_ERROR:
            return "artifact error";
        case RVRT_CODEC_STATUS_OUT_OF_RANGE:
            return "out of range";
        case RVRT_CODEC_STATUS_BAD_VALUE:
            return "bad value";
        case RVRT_CODEC_STATUS_UNSUPPORTED:
            return "unsupported";
        default:
            return "unknown";
    }
}
