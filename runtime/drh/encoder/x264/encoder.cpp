// Adapted from Barista (https://github.com/BetaZay/Barista), GPLv2
#include "drh/encoder/x264/encoder.h"
#include "drh/encoder/x264/native_encoder.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>


namespace barista::drh::x264
{
namespace
{
bool DefaultEnabled(const char* name)
{
    const char* value = std::getenv(name);
    return !value || std::strcmp(value, "0") != 0;
}

bool Is(const char* value, const char* expected)
{
    return value && std::strcmp(value, expected) == 0;
}

}

EncoderOptions OptionsFromEnvironment()
{
    const char* fastSearch = std::getenv("DRCD_FAST_ENCODE");
    const char* qp = std::getenv("DRCD_GAMEPAD_QP");
    EncoderOptions options{
        .fastSearch = fastSearch && std::strcmp(fastSearch, "1") == 0,
        .disablePlanarPrediction = DefaultEnabled("DRCD_DISABLE_PLANAR_PREDICTION"),
        .gamepadQp = qp && !std::strcmp(qp, "28") ? 28 : qp && !std::strcmp(qp, "30") ? 30 : 32,
        .quality = Is(std::getenv("RECOMP_DRH_ENCODER"), "quality"),
    };
    const char* motion = std::getenv("RECOMP_DRH_MOTION");
    if (Is(motion, "zero")) options.motion = Motion::Zero;
    else if (Is(motion, "integer")) options.motion = Motion::Integer;
    if (const char* kbps = std::getenv("RECOMP_DRH_KBPS"))
        options.kbps = std::clamp(std::atoi(kbps), 1000, 40000);
    return options;
}

std::unique_ptr<VideoEncoder> CreateEncoder(const EncoderOptions& options)
{
    return std::make_unique<NativeEncoder>(options);
}
}
