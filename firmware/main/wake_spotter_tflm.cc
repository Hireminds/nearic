#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "sdkconfig.h"

#if defined(CONFIG_IDF_TARGET_ESP32S3)
#include "esp_nn.h"
#endif

#include "flatbuffers/flatbuffers.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/system_setup.h"
#include "tensorflow/lite/micro/schema/schema_generated.h"

namespace {

using SpotterOpResolver = tflite::MicroMutableOpResolver<20>;

constexpr size_t kFastScratchBytes = 16U * 1024U;

const tflite::Model *g_model = nullptr;
SpotterOpResolver *g_resolver = nullptr;
tflite::MicroInterpreter *g_interpreter = nullptr;
alignas(16) uint8_t g_resolver_storage[sizeof(SpotterOpResolver)];
alignas(16) uint8_t g_interpreter_storage[sizeof(tflite::MicroInterpreter)];
uint8_t *g_fast_scratch = nullptr;
bool g_in_spotter_invoke = false;
bool g_system_initialized = false;
size_t g_input_frames = 49U;

uint8_t *alloc_fast_scratch_aligned16(size_t bytes)
{
    const size_t aligned = (bytes + 15U) & ~((size_t)15U);
    void *ptr = heap_caps_aligned_calloc(16U, 1U, aligned, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (ptr == nullptr) {
        ptr = heap_caps_aligned_calloc(16U, 1U, aligned, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (ptr == nullptr) {
        ptr = heap_caps_aligned_calloc(16U, 1U, aligned, MALLOC_CAP_8BIT);
    }
    return static_cast<uint8_t *>(ptr);
}

void bind_fast_scratch()
{
    if (g_fast_scratch == nullptr) {
        g_fast_scratch = alloc_fast_scratch_aligned16(kFastScratchBytes);
    }
#if defined(CONFIG_IDF_TARGET_ESP32S3)
    if (g_fast_scratch != nullptr) {
        esp_nn_set_conv_preferred_scratch_buf_esp32s3(g_fast_scratch, kFastScratchBytes);
        esp_nn_set_depthwise_conv_preferred_scratch_buf_esp32s3(g_fast_scratch, kFastScratchBytes);
    }
#endif
}

void release_fast_scratch()
{
#if defined(CONFIG_IDF_TARGET_ESP32S3)
    esp_nn_set_conv_preferred_scratch_buf_esp32s3(nullptr, 0);
    esp_nn_set_depthwise_conv_preferred_scratch_buf_esp32s3(nullptr, 0);
#endif
    if (g_fast_scratch != nullptr) {
        free(g_fast_scratch);
        g_fast_scratch = nullptr;
    }
}

SpotterOpResolver *ensure_resolver()
{
    if (g_resolver != nullptr) {
        return g_resolver;
    }
    auto *res = new (g_resolver_storage) SpotterOpResolver();
    res->AddConv2D();
    res->AddDepthwiseConv2D();
    res->AddFullyConnected();
    res->AddReshape();
    res->AddSoftmax();
    res->AddLogistic();
    res->AddQuantize();
    res->AddDequantize();
    res->AddMean();
    res->AddAveragePool2D();
    res->AddMaxPool2D();
    res->AddAdd();
    res->AddMul();
    res->AddSub();
    res->AddRelu();
    res->AddRelu6();
    res->AddPad();
    res->AddConcatenation();
    res->AddStridedSlice();
    res->AddPack();
    g_resolver = res;
    return g_resolver;
}

} // namespace

#if defined(CONFIG_IDF_TARGET_ESP32S3)
extern "C" {

void __real_esp_nn_conv_s8_esp32s3(const data_dims_t *input_dims,
                                   const int8_t *input,
                                   const data_dims_t *filter_dims,
                                   const int8_t *filter_data,
                                   const int32_t *bias,
                                   const data_dims_t *output_dims,
                                   int8_t *out_data,
                                   const conv_params_t *conv_params,
                                   const quant_data_t *quant_data);

void esp_nn_conv_s8_mult8_1x1_esp32s3(const int8_t *input_data,
                                      uint16_t input_wd,
                                      uint16_t input_ht,
                                      uint16_t in_channels,
                                      int32_t input_offset,
                                      const int8_t *filter_aligned,
                                      const int32_t *bias,
                                      int8_t *out_data,
                                      uint16_t out_wd,
                                      uint16_t out_ht,
                                      uint16_t out_channels,
                                      int32_t out_offset,
                                      const int32_t *out_shift,
                                      const int32_t *out_mult,
                                      int32_t activation_min,
                                      int32_t activation_max,
                                      void *buffer,
                                      int table_ready);

/*
 * Fast PIE SIMD path for unpadded 1D temporal Conv2D (H x 1, W == 1, e.g. the 5x1 stem of
 * SE-BCResNet accounting for 46% of total MACs). In NHWC with W == 1, filter_ht consecutive time
 * rows form a contiguous (filter_ht * channels) slice in identical (fy, ic) order to each output
 * channel's filter vector, reducing the layer to 8-position tiles of mult8_1x1 in internal SRAM.
 */
void __wrap_esp_nn_conv_s8_esp32s3(const data_dims_t *input_dims,
                                   const int8_t *input,
                                   const data_dims_t *filter_dims,
                                   const int8_t *filter_data,
                                   const int32_t *bias,
                                   const data_dims_t *output_dims,
                                   int8_t *out_data,
                                   const conv_params_t *conv_params,
                                   const quant_data_t *quant_data)
{
    if (g_in_spotter_invoke && g_fast_scratch != nullptr &&
        input_dims != nullptr && filter_dims != nullptr && output_dims != nullptr &&
        conv_params != nullptr && quant_data != nullptr &&
        input_dims->width == 1 && output_dims->width == 1 &&
        filter_dims->width == 1 && filter_dims->height > 1 &&
        conv_params->padding.width == 0 && conv_params->padding.height == 0 &&
        conv_params->stride.width == 1 && conv_params->stride.height >= 1 &&
        conv_params->dilation.width <= 1 && conv_params->dilation.height <= 1 &&
        conv_params->in_offset >= -127 && conv_params->in_offset <= 128 &&
        input_dims->channels > 0 && input_dims->channels == filter_dims->channels &&
        output_dims->height > 0 && output_dims->channels > 0 &&
        (output_dims->channels % 8) == 0) {
        const size_t channels = static_cast<size_t>(input_dims->channels);
        const size_t filter_ht = static_cast<size_t>(filter_dims->height);
        const size_t stride_ht = static_cast<size_t>(conv_params->stride.height);
        const size_t out_ht = static_cast<size_t>(output_dims->height);
        const size_t out_ch = static_cast<size_t>(output_dims->channels);
        const size_t win_len = filter_ht * channels;
        if (win_len <= 1024U && (win_len % 8U) == 0U &&
            (out_ht - 1U) * stride_ht + filter_ht <= static_cast<size_t>(input_dims->height)) {
            const size_t work_bytes = (16U * win_len + 16U * out_ch + 15U) & ~((size_t)15U);
            const size_t in_tile_bytes = (8U * win_len + 15U) & ~((size_t)15U);
            const size_t out_tile_bytes = (8U * out_ch + 15U) & ~((size_t)15U);
            const size_t base_bytes = work_bytes + in_tile_bytes + out_tile_bytes;
            const size_t filter_bytes = win_len * out_ch;
            /* Reserve 16 readable zeroed bytes past filter end per mult8_1x1 .S contract. */
            if (base_bytes + filter_bytes + 16U <= kFastScratchBytes) {
                uint8_t *work = g_fast_scratch;
                int8_t *in_tile = reinterpret_cast<int8_t *>(g_fast_scratch + work_bytes);
                int8_t *out_tile = reinterpret_cast<int8_t *>(g_fast_scratch + work_bytes + in_tile_bytes);
                int8_t *filter_staged = reinterpret_cast<int8_t *>(g_fast_scratch + base_bytes);
                memcpy(filter_staged, filter_data, filter_bytes);
                memset(filter_staged + filter_bytes, 0, 16U);

                const int8_t pad_fill = static_cast<int8_t>(-conv_params->in_offset);
                for (size_t pos0 = 0; pos0 < out_ht; pos0 += 8U) {
                    const size_t chunk = (out_ht - pos0 < 8U) ? (out_ht - pos0) : 8U;
                    for (size_t p = 0; p < chunk; ++p) {
                        memcpy(in_tile + p * win_len,
                               input + ((pos0 + p) * stride_ht) * channels,
                               win_len);
                    }
                    if (chunk < 8U) {
                        memset(in_tile + chunk * win_len, pad_fill, (8U - chunk) * win_len);
                    }
                    esp_nn_conv_s8_mult8_1x1_esp32s3(
                        in_tile,
                        8U,
                        1U,
                        static_cast<uint16_t>(win_len),
                        conv_params->in_offset,
                        filter_staged,
                        bias,
                        out_tile,
                        8U,
                        1U,
                        static_cast<uint16_t>(out_ch),
                        conv_params->out_offset,
                        quant_data->shift,
                        quant_data->mult,
                        conv_params->activation.min,
                        conv_params->activation.max,
                        work,
                        pos0 > 0U ? 1 : 0);
                    memcpy(out_data + pos0 * out_ch, out_tile, chunk * out_ch);
                }
                return;
            }
        }
    }
    __real_esp_nn_conv_s8_esp32s3(input_dims, input, filter_dims, filter_data,
                                  bias, output_dims, out_data, conv_params, quant_data);
}

} // extern "C"
#endif

extern "C" void nearic_tflm_release(void)
{
    if (g_interpreter != nullptr) {
        g_interpreter->~MicroInterpreter();
        g_interpreter = nullptr;
    }
    release_fast_scratch();
    g_model = nullptr;
    g_input_frames = 49U;
}

extern "C" size_t nearic_tflm_input_frames(void)
{
    return g_input_frames;
}

extern "C" bool nearic_tflm_bind_model(const uint8_t *weights,
                                       size_t weights_len,
                                       uint8_t *arena,
                                       size_t arena_len)
{
    nearic_tflm_release();
    if (weights == nullptr || weights_len < 64 || arena == nullptr || arena_len < 16384) {
        return false;
    }
    if (memcmp(weights + 4, "TFL3", 4) != 0) {
        return false;
    }
    /* Bounds-check every FlatBuffer vtable, vector, and tensor offset before touching GetModel(). */
    flatbuffers::Verifier verifier(weights, weights_len);
    if (!tflite::VerifyModelBuffer(verifier)) {
        return false;
    }
    if (!g_system_initialized) {
        tflite::InitializeTarget();
        g_system_initialized = true;
    }
    const tflite::Model *model = tflite::GetModel(weights);
    if (model == nullptr || model->version() != TFLITE_SCHEMA_VERSION ||
        model->subgraphs() == nullptr || model->subgraphs()->size() == 0) {
        return false;
    }
    bind_fast_scratch();
    SpotterOpResolver *resolver = ensure_resolver();
    auto *interp = new (g_interpreter_storage) tflite::MicroInterpreter(model, *resolver, arena, arena_len);
    if (interp->AllocateTensors() != kTfLiteOk) {
        interp->~MicroInterpreter();
        release_fast_scratch();
        return false;
    }
    if (interp->inputs_size() < 1 || interp->outputs_size() < 1) {
        interp->~MicroInterpreter();
        release_fast_scratch();
        return false;
    }
    TfLiteTensor *input = interp->input(0);
    TfLiteTensor *output = interp->output(0);
    if (input == nullptr || output == nullptr ||
        input->type != kTfLiteInt8 ||
        (input->bytes % 40U) != 0U ||
        (input->bytes / 40U) < 32U ||
        (input->bytes / 40U) > 64U ||
        (output->type != kTfLiteInt8 && output->type != kTfLiteUInt8 && output->type != kTfLiteFloat32) ||
        output->bytes < 1U) {
        interp->~MicroInterpreter();
        release_fast_scratch();
        return false;
    }
    g_model = model;
    g_interpreter = interp;
    g_input_frames = input->bytes / 40U;
    return true;
}

extern "C" bool nearic_tflm_eval_window(const int8_t *mel_flat,
                                        size_t elem_count,
                                        uint8_t *out_prob_scaled)
{
    if (out_prob_scaled != nullptr) {
        *out_prob_scaled = 0;
    }
    const size_t expected_elems = g_input_frames * 40U;
    if (g_interpreter == nullptr || mel_flat == nullptr || elem_count < expected_elems) {
        return false;
    }
    TfLiteTensor *input = g_interpreter->input(0);
    memcpy(input->data.int8, mel_flat, expected_elems);
    g_in_spotter_invoke = true;
    const TfLiteStatus status = g_interpreter->Invoke();
    g_in_spotter_invoke = false;
    if (status != kTfLiteOk) {
        return false;
    }
    const TfLiteTensor *output = g_interpreter->output(0);
    const size_t wake_idx = (output->bytes >= 2U) ? 1U : 0U;
    float p = 0.0f;
    if (output->type == kTfLiteInt8) {
        const float scale = output->params.scale > 0.0f ? output->params.scale : (1.0f / 256.0f);
        p = ((float)output->data.int8[wake_idx] - (float)output->params.zero_point) * scale;
    } else if (output->type == kTfLiteUInt8) {
        const float scale = output->params.scale > 0.0f ? output->params.scale : (1.0f / 255.0f);
        p = ((float)output->data.uint8[wake_idx] - (float)output->params.zero_point) * scale;
    } else if (output->type == kTfLiteFloat32) {
        p = output->data.f[wake_idx];
    }
    if (p < 0.0f) p = 0.0f;
    if (p > 1.0f) p = 1.0f;
    *out_prob_scaled = (uint8_t)(p * 100.0f + 0.5f);
    return true;
}
