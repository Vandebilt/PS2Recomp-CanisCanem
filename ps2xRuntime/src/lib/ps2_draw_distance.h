#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>

// How far away the things and the people of Bully (SLUS-21269) appear. The console, with 640 x 448 points and little to spare, put
// people in the street from 25 to 45 metres away and took them out at 55, and let the detail of a building go when it was a few dozen
// points high. In a big sharp picture that is seen happening, and a computer has the time to do it farther away. The game has room for
// 24 people, however: beyond half as far again they are too spread out, and the streets look empty. Up to there they cost nothing, as
// fewer of them are near; things do cost, and more of them mean fewer pictures per second where there is no time to spare.
namespace ps2_host
{
    inline std::atomic<int> drawDistance{100}; // percent of the console's, or 0 for AutoDistance: see Settings
    inline constexpr float kPeopleFarthest = 1.5f;

    // How far away things appear when the computer is to decide. It goes out little by little while there is time to spare and comes back
    // at once when there is not enough. In between it stays, or things would come and go by themselves.
    class AutoDistance
    {
    public:
        static constexpr double kFarthest = 1.5;

        // After each picture: the milliseconds that the busiest of the threads has worked on it, and those that a picture lasts. Returns
        // how many times farther than on the console.
        double step(double worked, double lasts)
        {
            const double seconds = lasts / 1000.0;
            m_load += (std::min(worked / lasts, 2.0) - m_load) * std::min(seconds / 0.4, 1.0);
            if (m_load > 0.92)
                m_farther -= seconds;
            else if (m_load < 0.78)
                m_farther += seconds / 8.0;
            return m_farther = std::clamp(m_farther, 1.0, kFarthest);
        }

    private:
        double m_load = 1.0, m_farther = 1.0;
    };

    class BullyDistances
    {
    public:
        // The thread that runs the game, between two pictures: how many times farther than on the console.
        void apply(uint8_t *ram, float things, float people)
        {
            constexpr uint32_t kThings = 0x686DBCu; // what the camera multiplies the distance of every model by
            constexpr uint32_t kPeople = 0x5E4E5Cu; // where the one that puts people in the streets is
            constexpr uint32_t kStreet = 0x7838u;   // in it: they go beyond this; in view, they come from this, to this; out of view, they go beyond this
            m_things.set(ram + kThings, things);
            uint32_t manager;
            std::memcpy(&manager, ram + kPeople, sizeof(manager));
            if (manager < 0x00100000u || manager > 0x02000000u - 0x8000u || (manager & 3u) != 0u)
                return;
            for (size_t i = 0u; i < m_people.size(); ++i)
                m_people[i].set(ram + manager + kStreet + 4u * static_cast<uint32_t>(i), people);
        }

    private:
        struct Distance
        {
            float own = 0.0f, put = 0.0f; // what the game wants, what is there

            void set(uint8_t *place, float farther)
            {
                float now;
                std::memcpy(&now, place, sizeof(now));
                if (!(now > 0.0f && now < 10000.0f))
                    return; // it has not begun yet
                if (now != put)
                    own = now;
                put = own * farther;
                if (put != now)
                    std::memcpy(place, &put, sizeof(put));
            }
        };

        Distance m_things;
        std::array<Distance, 4> m_people;
    };
}
