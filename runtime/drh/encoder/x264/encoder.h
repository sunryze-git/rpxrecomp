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
    // The quality preset: motion search and rate control. Otherwise the encoder codes zero motion
    // at the fixed gamepadQp.
    bool quality = false;
    Motion motion = Motion::Subpel;
    int kbps = 8000;
};

EncoderOptions OptionsFromEnvironment();
std::unique_ptr<VideoEncoder> CreateEncoder(const EncoderOptions& options);
}
