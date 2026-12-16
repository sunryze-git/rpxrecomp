// Adapted from Barista (https://github.com/BetaZay/Barista), GPLv2
#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>

namespace barista::drh
{
// The caller synchronizes updates and reads. Some drivers (including rtw88)
// put only TSF's low 32 bits into radiotap's 64-bit field. Keep the kernel RX
// timestamp as the anchor, but compare those counters modulo 2^32.
class MonitorTsfClock
{
public:
    bool Update(uint64_t tsf, int64_t sampledAtUs)
    {
        if (sampledAtUs <= 0)
            return false;
        if (m_initialized)
        {
            if (sampledAtUs <= m_sampledAtUs)
                return false;
            const int64_t wallDelta = sampledAtUs - m_sampledAtUs;
            if (!Matches(m_tsf, tsf, wallDelta))
            {
                // Single-sample hardware glitches (e.g. a ~4 s jump on mt7921e) must not pull the
                // media timeline off-track; only re-lock after consecutive samples agree on a new base.
                // Multiple MPDUs in one A-MPDU share a TSF and must not reset an in-progress re-lock.
                if (m_pendingCount > 0 && (sampledAtUs <= m_pendingSampledAtUs || tsf == m_pendingTsf))
                    return false;
                if (m_pendingCount > 0 && Matches(m_pendingTsf, tsf, sampledAtUs - m_pendingSampledAtUs))
                {
                    m_pendingTsf = tsf;
                    m_pendingSampledAtUs = sampledAtUs;
                    if (++m_pendingCount >= kRelockSamples)
                    {
                        m_tsf = tsf;
                        m_sampledAtUs = sampledAtUs;
                        m_pendingCount = 0;
                        return true;
                    }
                }
                else
                {
                    m_pendingTsf = tsf;
                    m_pendingSampledAtUs = sampledAtUs;
                    m_pendingCount = 1;
                }
                return false;
            }
            m_pendingCount = 0;
        }
        m_tsf = tsf;
        m_sampledAtUs = sampledAtUs;
        m_initialized = true;
        return true;
    }

    bool Initialized() const { return m_initialized; }

    std::optional<uint32_t> Timestamp(int64_t nowUs) const
    {
        if (!m_initialized)
            return {};
        const uint64_t elapsed = nowUs <= m_sampledAtUs ? 0ULL : static_cast<uint64_t>(nowUs - m_sampledAtUs);
        return static_cast<uint32_t>(m_tsf + elapsed);
    }

private:
    static constexpr unsigned kRelockSamples = 3;

    static bool Matches(uint64_t previousTsf, uint64_t tsf, int64_t wallDelta)
    {
        if (wallDelta <= 0)
            return false;
        const int64_t maxResidual = 50000 + std::min<int64_t>(wallDelta / 1000, 1000000);
        int64_t tsfDelta = 0;
        if (tsf <= std::numeric_limits<uint32_t>::max() &&
            previousTsf <= std::numeric_limits<uint32_t>::max())
        {
            const uint32_t advance = static_cast<uint32_t>(tsf) - static_cast<uint32_t>(previousTsf);
            // Serial ordering is ambiguous at half the counter range.
            // Reject duplicates and reordered samples on either side of
            // wrap; a zero counter itself is a valid sample.
            if (advance == 0 || advance >= 0x80000000u || wallDelta >= 0x80000000LL)
                return false;
            tsfDelta = static_cast<int64_t>(advance);
        }
        else
        {
            if (tsf <= previousTsf)
                return false;
            const uint64_t diff = tsf - previousTsf;
            if (diff > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
                return false;
            tsfDelta = static_cast<int64_t>(diff);
        }
        const int64_t residual = tsfDelta - wallDelta;
        return residual >= -maxResidual && residual <= maxResidual;
    }

    uint64_t m_tsf = 0;
    int64_t m_sampledAtUs = 0;
    bool m_initialized = false;
    uint64_t m_pendingTsf = 0;
    int64_t m_pendingSampledAtUs = 0;
    unsigned m_pendingCount = 0;
};
}
