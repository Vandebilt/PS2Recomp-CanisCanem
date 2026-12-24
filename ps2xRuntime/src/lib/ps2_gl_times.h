#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <type_traits>

#if defined(_WIN32)
extern "C"
{
    // As windows.h declares them; it cannot be included next to raylib.
    __declspec(dllimport) void *__stdcall GetModuleHandleA(const char *);
    __declspec(dllimport) void *__stdcall GetProcAddress(void *, const char *);
}
#endif

// How long the graphics card works on each part of what the window does with a picture: a [window] line every five seconds, with
// PS2X_GFX_STATS=2. The parts cannot be one inside another.
namespace ps2_host
{
    class GlTimes
    {
    public:
        enum Part : size_t
        {
            kPicture,  // clean letters and smooth edges
            kMovement, // looking for what moves
            kTrails,
            kWindow,   // what is done again at every refresh
            kParts
        };

        void begin(Part part)
        {
#if defined(_WIN32)
            if (!m_tried)
                load();
            if (!m_works)
                return;
            Query &query = m_queries[m_next];
            if (query.id == 0u)
                m_gl.genQueries(1, &query.id);
            else if (query.pending)
                collect(query);
            query.part = part;
            query.pending = true;
            m_gl.beginQuery(kTimeElapsed, query.id);
#else
            static_cast<void>(part);
#endif
        }

        void end()
        {
#if defined(_WIN32)
            if (!m_works)
                return;
            m_gl.endQuery(kTimeElapsed);
            m_next = (m_next + 1u) % m_queries.size();
#endif
        }

        // Once for each frame of the window, at the moment `now`, in seconds.
        void tell(double now)
        {
            if (!m_works || now - m_told < 5.0)
                return;
            static constexpr std::array<const char *, kParts> kNames = {"picture", "movement", "trails", "window"};
            std::fprintf(stderr, "[window] each second, ms of the graphics card:");
            for (size_t part = 0u; part < kParts; ++part)
                std::fprintf(stderr, " %s %.0f (%.2f x %.0f)", kNames[part], m_spent[part] / 1.0e6 / (now - m_told), m_count[part] != 0u ? m_spent[part] / 1.0e6 / m_count[part] : 0.0, m_count[part] / (now - m_told));
            std::fprintf(stderr, "\n");
            m_told = now;
            m_spent = {};
            m_count = {};
        }

    private:
        bool m_tried = false, m_works = false;
        double m_told = 0.0;
        std::array<double, kParts> m_spent{}; // nanoseconds
        std::array<uint32_t, kParts> m_count{};

#if defined(_WIN32)
        static constexpr unsigned int kTimeElapsed = 0x88BFu, kQueryResult = 0x8866u;

        struct Query
        {
            unsigned int id = 0u;
            Part part = kPicture;
            bool pending = false;
        };

        struct Functions
        {
            void(__stdcall *genQueries)(int, unsigned int *);
            void(__stdcall *beginQuery)(unsigned int, unsigned int);
            void(__stdcall *endQuery)(unsigned int);
            void(__stdcall *getQueryObjectui64v)(unsigned int, unsigned int, uint64_t *);
        };

        void load()
        {
            m_tried = true;
            const char *stats = std::getenv("PS2X_GFX_STATS");
            void *const library = GetModuleHandleA("opengl32.dll");
            if (stats == nullptr || stats[0] != '2' || library == nullptr)
                return;
            using Lookup = void *(__stdcall *)(const char *);
            const auto extension = reinterpret_cast<Lookup>(GetProcAddress(library, "wglGetProcAddress"));
            m_works = extension != nullptr;
            const auto find = [&](auto &function, const char *name)
            {
                function = m_works ? reinterpret_cast<std::remove_reference_t<decltype(function)>>(extension(name)) : nullptr;
                m_works = m_works && function != nullptr;
            };
            find(m_gl.genQueries, "glGenQueries");
            find(m_gl.beginQuery, "glBeginQuery");
            find(m_gl.endQuery, "glEndQuery");
            find(m_gl.getQueryObjectui64v, "glGetQueryObjectui64v");
        }

        // There are enough of them for this one to be many frames old: nobody waits.
        void collect(Query &query)
        {
            uint64_t nanoseconds = 0u;
            m_gl.getQueryObjectui64v(query.id, kQueryResult, &nanoseconds);
            m_spent[query.part] += static_cast<double>(nanoseconds);
            ++m_count[query.part];
            query.pending = false;
        }

        Functions m_gl{};
        std::array<Query, 64> m_queries{};
        size_t m_next = 0u;
#endif
    };
}
