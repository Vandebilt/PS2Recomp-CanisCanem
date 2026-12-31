#ifndef PS2_PICTURE_PACER_H
#define PS2_PICTURE_PACER_H

#include <algorithm>
#include <cmath>
#include <utility>

namespace ps2_host
{
    // For how many refreshes of the monitor each picture stays on it, when it can be the same number for all of them. Otherwise 0.
    inline int refreshesForEach(double refreshesPerSecond, double picturesPerSecond)
    {
        if (refreshesPerSecond <= 0.0 || picturesPerSecond <= 0.0)
            return 0;
        const double each = refreshesPerSecond / picturesPerSecond, whole = std::round(each);
        return whole >= 1.0 && std::abs(each - whole) < 0.05 * whole ? static_cast<int>(whole) : 0;
    }

    // Which of the finished pictures goes to the monitor. To take the newest one in each refresh is right with refreshes to spare. With one for
    // each picture, one that is ready a moment late leaves the last one there for two refreshes, and of the two that there are at the next
    // one is never seen. Here they go in line and each stays for as long as the others: the first that is late makes the line one longer, and
    // from then on there is always one at hand.
    class PicturePacer
    {
    public:
        // Once for each refresh, with how many finished pictures the monitor has not had: which of them goes there now, 0 being the oldest,
        // or -1 for the last one to go on. With 0 refreshes for `each`, the newest.
        int next(int waiting, int each)
        {
            ++m_held;
            const bool due = m_held >= each;
            if (waiting <= 0)
            {
                // Late. If the line has just been made shorter it was not longer than it had to be.
                if (each > 0 && m_held == each && std::exchange(m_shortened, false))
                    m_patience = std::min(m_patience * 2, kMostPatience);
                m_calm = 0;
                return -1;
            }
            if (each <= 0 || waiting > kLongest)
            {
                m_calm = 0;
                return take(waiting - 1);
            }
            if (!due)
                return -1;
            // One more than needed at every turn for a good while: it is only delay, and one refresh less for this one takes it away.
            m_calm = waiting > 1 ? m_calm + each : 0;
            if (m_calm < m_patience)
                return take(0);
            m_calm = 0;
            m_shortened = true;
            const int chosen = take(each > 1 ? 0 : 1);
            m_held = each > 1 ? 1 : 0;
            return chosen;
        }

    private:
        static constexpr int kLongest = 3, kMostPatience = 16384; // pictures; refreshes

        int take(int which)
        {
            m_held = 0;
            return which;
        }

        int m_held = 0;       // refreshes since the last picture went there
        int m_calm = 0;       // refreshes for which there has been one more than needed
        int m_patience = 512; // and for how many there has to be before the line is made shorter
        bool m_shortened = false;
    };
}

#endif // PS2_PICTURE_PACER_H
