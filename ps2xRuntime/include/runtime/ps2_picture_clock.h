#ifndef PS2_PICTURE_CLOCK_H
#define PS2_PICTURE_CLOCK_H

#include <algorithm>
#include <cmath>

namespace ps2_host
{
    // Which moment to show between the last two pictures of the game, for a monitor that is refreshed more often. The scene goes one
    // picture behind the game, so that there is always one to go to; it follows the pace at which they come, not the moment when each
    // one does, which is never exact.
    class PictureClock
    {
    public:
        // A new picture, at `now` (seconds).
        void arrived(double now)
        {
            const double since = now - m_last;
            m_last = now;
            if (since > 0.0 && since < 0.15)
                m_period += (since - m_period) * (std::abs(since - m_period) > m_period * 0.5 ? 0.02 : 0.08);
            // How far the scene is from the picture that has just stopped being the newest: 1 means that it was there already.
            m_position = std::clamp(m_position - 1.0, -0.5, 0.35);
        }

        // From 0, the picture before the last, to 1, the last one.
        double phase(double now)
        {
            const double since = std::clamp(now - m_asked, 0.0, 0.1);
            m_asked = now;
            // It should be at `ideal`; the difference is made up little by little, which the eye does not see.
            const double ideal = (now - m_last) / m_period;
            m_position += since / m_period;
            m_position += std::clamp(ideal - m_position, -0.6, 0.6) * std::min(since * 6.0, 0.25);
            m_position = std::min(m_position, 1.0);
            return std::clamp(m_position, 0.0, 1.0);
        }

        double period() const { return m_period; }
        double last() const { return m_last; } // when the newest came

    private:
        double m_period = 1.0 / 60.0, m_last = -1.0, m_asked = 0.0, m_position = 1.0;
    };
}

#endif // PS2_PICTURE_CLOCK_H
