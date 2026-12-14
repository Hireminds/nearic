#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "flatbuffers/flatbuffers.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/system_setup.h"
#include "tensorflow/lite/micro/schema/schema_generated.h"

namespace {

using SpotterOpResolver = tflite::MicroMutableOpResolver<20>;

const tflite::Model *g_model = nullptr;
SpotterOpResolver *g_resolver = nullptr;
tflite::MicroInterpreter *g_interpreter = nullptr;
alignas(16) uint8_t g_resolver_storage[sizeof(SpotterOpResolver)];
alignas(16) uint8_t g_interpreter_storage[sizeof(tflite::MicroInterpreter)];
bool g_system_initialized = false;
size_t g_input_frames = 49U;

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

extern "C" void nearic_tflm_release(void)
{
    if (g_interpreter != nullptr) {
        g_interpreter->~MicroInterpreter();
        g_interpreter = nullptr;
    }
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
    SpotterOpResolver *resolver = ensure_resolver();
    auto *interp = new (g_interpreter_storage) tflite::MicroInterpreter(model, *resolver, arena, arena_len);
    if (interp->AllocateTensors() != kTfLiteOk) {
        interp->~MicroInterpreter();
        return false;
    }
    if (interp->inputs_size() < 1 || interp->outputs_size() < 1) {
        interp->~MicroInterpreter();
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
    if (g_interpreter->Invoke() != kTfLiteOk) {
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
