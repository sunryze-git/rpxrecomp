// Adapted from Barista (https://github.com/BetaZay/Barista), GPLv2
#pragma once

#include "drh/encoder/encoder.h"

#include <memory>

namespace barista::drh::x264
{
enum class Motion { Zero, Integer, Subpel };

struct EncoderOptions
{
    bool fastSearch = false;
    bool disablePlanarPrediction = true;
    int gamepadQp = 32;
    // The quality preset (default): bounded motion search and rate control. Set false
    // (RECOMP_DRH_ENCODER=native) to fall back to Barista's zero-motion fixed-QP preset.
    bool quality = true;
    Motion motion = Motion::Subpel;
    int kbps = 8000;
};

EncoderOptions OptionsFromEnvironment();
std::unique_ptr<VideoEncoder> CreateEncoder(const EncoderOptions& options);
}
