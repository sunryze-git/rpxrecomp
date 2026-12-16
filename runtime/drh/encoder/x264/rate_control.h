// Rate control for the quality preset of the native encoder (Cafe, not from Barista).
#pragma once

#include "drh/encoder/encoder.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace barista::drh::x264
{
// Chooses the quantizer of each frame and raises it for the remaining rows of a frame that outruns
// its budget. Every frame still starts at the implicit slice QP 32; the first coded macroblock's
// mb_qp_delta moves to these values.
class RateControl
{
public:
    // Real Wii U console captures use QP 1..51 (mostly 12..24 on UI/Menu). Stopping at 14 lets clean
    // scenes use the available link budget cleanly while staying well inside the [-26, 25] delta
    // range from the implicit slice QP 32.
    static constexpr int MinQp = 14, MaxQp = 46;

    explicit RateControl(int kbps) : m_target(std::max(kbps, 1) * 1000.0 / 8 / 59.94) {}

    void BeginFrame(bool idr)
    {
        m_idr = idr;
        // IDRs may exceed the average; the debt they leave is repaid slowly by later frames.
        m_budget = idr ? m_target * IdrBudget : std::max(m_target / 4, m_target - m_debt / 24);
        int qp = 24;
        // Before the first P frame, guess a third of the IDR's size at the same quantizer.
        if (const double complexity = m_complexity[idr] ? m_complexity[idr] : m_complexity[1] / 3)
            qp = int(std::lround(32 + 6 * std::log2(complexity / m_budget)));
        // Step down slowly so quality settles smoothly without oscillating, but allow a slightly
        // faster upward step if scene complexity jumps after a quiet low-QP frame.
        if (!idr && m_complexity[0])
            qp = std::clamp(qp, m_lastQp[0] - 2, m_lastQp[0] + 4);
        if (idr && m_complexity[0])
            qp = std::max(qp, m_lastQp[0] - 3);
        m_qp = std::clamp(qp, MinQp, MaxQp - 6);
        m_raise = 0;
        m_qpSum = 0;
    }

    int MacroblockQp(unsigned index, size_t bytes)
    {
        constexpr unsigned rowMbs = DrcVideoMacroblocksPerRow, rows = DrcVideoHeight / 16;
        if (index && index % rowMbs == 0 && m_raise < 24)
        {
            const double progress = double(index / rowMbs) / rows;
            if (bytes > m_budget * (1.5 * progress + 0.3))
                m_raise = std::min(m_raise + 4, 24);
            else if (bytes > m_budget * (1.5 * progress + 0.1))
                m_raise = std::min(m_raise + 2, 24);
        }
        const int qp = std::min(m_qp + m_raise, MaxQp);
        m_qpSum += qp;
        return qp;
    }

    void EndFrame(size_t bytes)
    {
        // Bytes the frame would have taken at QP 32, assuming size halves every six steps.
        const double complexity =
            double(std::max<size_t>(bytes, 1)) * std::exp2((double(m_qpSum) / MacroblockCount - 32) / 6);
        double& smoothed = m_complexity[m_idr];
        smoothed = smoothed && !m_idr ? 0.6 * smoothed + 0.4 * complexity : complexity;
        m_lastQp[m_idr] = m_qp;
        m_debt = std::clamp(m_debt + double(bytes) - m_target, -2 * m_target, 8 * m_target);
    }

private:
    static constexpr double IdrBudget = 2.5;
    static constexpr unsigned MacroblockCount = DrcVideoMacroblocksPerChunk * DrcVideoChunkCount;
    double m_target;
    // Indexed by IDR.
    std::array<double, 2> m_complexity{};
    std::array<int, 2> m_lastQp{};
    double m_debt = 0, m_budget = 0;
    int m_qp = 30, m_raise = 0;
    long m_qpSum = 0;
    bool m_idr = false;
};
}
