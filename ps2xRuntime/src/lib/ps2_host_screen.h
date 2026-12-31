#ifndef PS2_HOST_SCREEN_H
#define PS2_HOST_SCREEN_H

#include "ps2_button_textures.h"
#include "ps2_draw_distance.h"
#include "ps2_screen_awake.h"
#include "ps2_gl_times.h"
#include "ps2_key_pictures.h"
#include "ps2_motion.h"
#include "ps2_monitor_pace.h"
#include "ps2_picture_pacer.h"
#include "ps2_host_backend.h"
#include "runtime/gs/gs_gpu_renderer.h"
#include "runtime/ps2_frame_rate.h"
#include "runtime/ps2_host_options.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_host_texts.h"
#include "runtime/ps2_key_bindings.h"
#include "runtime/ps2_keyboard_mouse.h"
#include "runtime/ps2_pause_rows.h"
#include "runtime/ps2_subtitles.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
extern "C" __declspec(dllimport) unsigned short __stdcall GetUserDefaultUILanguage(void); // windows.h does not get along with raylib
#endif
#ifdef PLATFORM_DESKTOP
extern "C" const char *GetKeyName(int key); // raylib has it and forgets to say so
#endif

// What the window does besides the game: how it shows the picture, the counter, the help, the settings and their keys.
namespace ps2_host
{
    // On its way to the window the picture gets clean letters, smooth edges and the brightness of the settings.
    inline constexpr const char *kPictureShader = R"(#version 330
in vec2 fragTexCoord;
in vec4 fragColor;
uniform sampler2D texture0;
uniform vec2 grid;       // the console's pixels across and down in the texture; 0 leaves them as they are
uniform int antialias;   // see ps2_host::Antialias
uniform float averaged;  // pixels of the texture that go into one, for supersampling
uniform float gamma;
out vec4 finalColor;

// The colour of a pixel of the console, and whether the whole of its square has it: the very same, because what is drawn in three
// dimensions is alike from one point to the next, above all where it is dark, and has no letters to rebuild.
bool consolePixel(ivec2 at, vec2 size, out vec3 colour)
{
    vec2 corner = vec2(clamp(at, ivec2(0), ivec2(grid) - 1)) * size;
    colour = texelFetch(texture0, ivec2(corner), 0).rgb;
    vec3 off = abs(colour - texelFetch(texture0, ivec2(corner + size - 1.0), 0).rgb);
    return max(off.r, max(off.g, off.b)) < 0.0045;
}

// Menus and texts are drawn dot by dot at the console's resolution, which in a larger picture gives squares of one colour.
// Where there are such squares, every point takes the colour with the most support around it: letters get clean outlines.
bool rebuild(out vec3 result)
{
    vec2 size = vec2(textureSize(texture0, 0)) / grid;
    vec2 place = fragTexCoord * grid - 0.5;
    ivec2 base = ivec2(floor(place));
    vec2 part = place - vec2(base);
    vec3 a, b, c, d;
    if (!consolePixel(base, size, a) || !consolePixel(base + ivec2(1, 0), size, b) || !consolePixel(base + ivec2(0, 1), size, c) || !consolePixel(base + ivec2(1, 1), size, d))
        return false;
    result = a;
    vec3 off = max(abs(a - b), max(abs(a - c), abs(a - d)));
    if (max(off.r, max(off.g, off.b)) < 0.05)
    {
        // a sky or a wall, with no outline to rebuild
        result = mix(mix(a, b, part.x), mix(c, d, part.x), part.y);
        return true;
    }

    vec3 colour[16];
    float weight[16], total = 0.0;
    for (int i = 0; i < 16; ++i)
    {
        ivec2 step = ivec2(i & 3, i >> 2) - 1;
        bool plain = consolePixel(base + step, size, colour[i]);
        vec2 away = part - vec2(step);
        weight[i] = plain ? exp(dot(away, away) * -1.389) : 0.0;
        total += weight[i];
    }
    vec3 sum = vec3(0.0);
    float all = 0.0;
    for (int i = 0; i < 16; ++i)
    {
        if (weight[i] == 0.0)
            continue;
        float support = 0.0;
        for (int j = 0; j < 16; ++j)
        {
            vec3 apart = colour[i] - colour[j];
            support += weight[j] * exp(dot(apart, apart) * -50.0);
        }
        support /= total;
        support *= support * support;
        float vote = weight[i] * support * support;
        sum += colour[i] * vote;
        all += vote;
    }
    result = sum / all;
    return true;
}

// The steps that are left along edges (leaves and fences are cut out of low-resolution textures) can be smoothed in several ways.
// All of them look at the picture in points `px` apart around the point `at`.
float lumaAt(vec2 at)
{
    return dot(textureLod(texture0, at, 0.0).rgb, vec3(0.299, 0.587, 0.114));
}

// The short form of FXAA, by Timothy Lottes: a blur along the edge.
vec3 blurredAlong(vec2 at, vec2 px)
{
    vec3 centre = textureLod(texture0, at, 0.0).rgb;
    float nw = lumaAt(at + vec2(-1.0, -1.0) * px), ne = lumaAt(at + vec2(1.0, -1.0) * px);
    float sw = lumaAt(at + vec2(-1.0, 1.0) * px), se = lumaAt(at + vec2(1.0, 1.0) * px);
    float m = dot(centre, vec3(0.299, 0.587, 0.114));
    float low = min(m, min(min(nw, ne), min(sw, se))), high = max(m, max(max(nw, ne), max(sw, se)));
    if (high - low < max(0.03, high * 0.1))
        return centre;
    vec2 dir = vec2(-((nw + ne) - (sw + se)), (nw + sw) - (ne + se));
    float reduce = max((nw + ne + sw + se) * 0.03125, 0.0078125);
    dir = clamp(dir / (min(abs(dir.x), abs(dir.y)) + reduce), vec2(-8.0), vec2(8.0)) * px;
    vec3 a = 0.5 * (textureLod(texture0, at - dir / 6.0, 0.0).rgb + textureLod(texture0, at + dir / 6.0, 0.0).rgb);
    vec3 b = a * 0.5 + 0.25 * (textureLod(texture0, at - dir * 0.5, 0.0).rgb + textureLod(texture0, at + dir * 0.5, 0.0).rgb);
    float lb = dot(b, vec3(0.299, 0.587, 0.114));
    return lb < low || lb > high ? a : b;
}

// The long form of FXAA: walks along the edge both ways until it ends, and the nearer the end is, the further it moves the point
// across the edge.
vec3 followed(vec2 at, vec2 px)
{
    vec3 centre = textureLod(texture0, at, 0.0).rgb;
    float m = dot(centre, vec3(0.299, 0.587, 0.114));
    float n = lumaAt(at - vec2(0.0, px.y)), s = lumaAt(at + vec2(0.0, px.y)), w = lumaAt(at - vec2(px.x, 0.0)), e = lumaAt(at + vec2(px.x, 0.0));
    float low = min(m, min(min(n, s), min(w, e))), high = max(m, max(max(n, s), max(w, e))), range = high - low;
    if (range < max(0.03, high * 0.1))
        return centre;
    float nw = lumaAt(at - px), se = lumaAt(at + px), ne = lumaAt(at + vec2(px.x, -px.y)), sw = lumaAt(at + vec2(-px.x, px.y));
    float level = abs(nw + sw - 2.0 * w) + 2.0 * abs(n + s - 2.0 * m) + abs(ne + se - 2.0 * e);
    float steep = abs(nw + ne - 2.0 * n) + 2.0 * abs(w + e - 2.0 * m) + abs(sw + se - 2.0 * s);
    bool isLevel = level >= steep;
    float before = isLevel ? n : w, after = isLevel ? s : e;
    float side = abs(before - m) >= abs(after - m) ? -1.0 : 1.0;
    float gradient = 0.25 * max(abs(before - m), abs(after - m));
    float middle = 0.5 * ((side < 0.0 ? before : after) + m);
    vec2 across = side * (isLevel ? vec2(0.0, px.y) : vec2(px.x, 0.0)), along = isLevel ? vec2(px.x, 0.0) : vec2(0.0, px.y);
    vec2 start = at + across * 0.5;
    float da = 0.0, db = 0.0, ea = 0.0, eb = 0.0;
    bool doneA = false, doneB = false;
    for (int i = 0; i < 14 && !(doneA && doneB); ++i)
    {
        float stride = i < 5 ? 1.0 : i < 10 ? 2.0 : 4.0;
        if (!doneA)
        {
            da += stride;
            ea = lumaAt(start - along * da) - middle;
            doneA = abs(ea) >= gradient;
        }
        if (!doneB)
        {
            db += stride;
            eb = lumaAt(start + along * db) - middle;
            doneB = abs(eb) >= gradient;
        }
    }
    bool right = ((da < db ? ea : eb) < 0.0) != (m < middle);
    float shift = right ? 0.5 - min(da, db) / (da + db) : 0.0;
    // Points that stand alone are not on any long edge.
    float alone = smoothstep(0.0, 1.0, abs((2.0 * (n + s + w + e) + nw + ne + sw + se) / 12.0 - m) / range);
    return textureLod(texture0, at + across * max(shift, alone * alone * 0.75), 0.0).rgb;
}

// How much of a pixel is under a line that goes over it from the height `a` to `b`.
float under(float a, float b)
{
    if (a >= 0.0 && b >= 0.0)
        return 0.5 * (a + b);
    if (a <= 0.0 && b <= 0.0)
        return 0.0;
    float up = max(a, b);
    return 0.5 * up * up / (up - min(a, b));
}

// Morphological antialiasing, after Alexander Reshetov and Jorge Jimenez: the edge between the point and its neighbour `across`
// is part of a stair. From where the stair turns at both ends comes the line that it stands for, and from the line, how much of
// the point belongs to the neighbour.
float covered(vec2 at, vec2 across, vec2 along, float limit)
{
    float ends[2], turns[2];
    for (int way = 0; way < 2; ++way)
    {
        vec2 ahead = way == 0 ? -along : along;
        float here = lumaAt(at), there = lumaAt(at + across);
        ends[way] = 0.0;
        turns[way] = 0.0;
        for (int i = 1; i <= 24; ++i)
        {
            float nextHere = lumaAt(at + ahead * float(i)), nextThere = lumaAt(at + ahead * float(i) + across);
            bool turnsHere = abs(nextHere - here) > limit, turnsThere = abs(nextThere - there) > limit;
            if (turnsHere || turnsThere || abs(nextHere - nextThere) < limit)
            {
                // The line leaves towards the side that changes.
                turns[way] = turnsHere == turnsThere ? 0.0 : turnsHere ? 0.5 : -0.5;
                break;
            }
            ends[way] = float(i);
            here = nextHere;
            there = nextThere;
        }
    }
    float whole = ends[0] + ends[1] + 1.0, from = ends[0], to = from + 1.0;
    if (turns[0] * turns[1] < 0.0)
        return under(mix(turns[0], turns[1], from / whole), mix(turns[0], turns[1], to / whole));
    float left = max(turns[0], 0.0), right = max(turns[1], 0.0);
    return under(left * (1.0 - 2.0 * from / whole), left * (1.0 - 2.0 * to / whole)) +
           under(right * (2.0 * from / whole - 1.0), right * (2.0 * to / whole - 1.0));
}

vec3 reshaped(vec2 at, vec2 px)
{
    vec3 centre = textureLod(texture0, at, 0.0).rgb;
    float m = dot(centre, vec3(0.299, 0.587, 0.114));
    vec2 x = vec2(px.x, 0.0), y = vec2(0.0, px.y);
    vec4 around = vec4(lumaAt(at - y), lumaAt(at + y), lumaAt(at - x), lumaAt(at + x)), steps = abs(around - m);
    float limit = max(0.03, max(m, max(max(around.x, around.y), max(around.z, around.w))) * 0.08);
    float strongest = max(max(steps.x, steps.y), max(steps.z, steps.w));
    if (strongest < limit)
        return centre;
    float edge = max(limit, strongest * 0.5); // next to a strong edge the weak ones are texture
    vec4 part = vec4(steps.x >= edge ? covered(at, -y, x, limit) : 0.0, steps.y >= edge ? covered(at, y, x, limit) : 0.0,
                     steps.z >= edge ? covered(at, -x, y, limit) : 0.0, steps.w >= edge ? covered(at, x, y, limit) : 0.0);
    // One way or the other: both at once would round the corners off.
    vec2 way = part.x + part.y >= part.z + part.w ? y : x;
    vec2 two = part.x + part.y >= part.z + part.w ? part.xy : part.zw;
    return centre * (1.0 - two.x - two.y) + textureLod(texture0, at - way, 0.0).rgb * two.x + textureLod(texture0, at + way, 0.0).rgb * two.y;
}

// The average of the points around, which count less the further they are and nothing from `reach` pixels of the texture on.
vec3 averageOf(vec2 at, vec2 reach)
{
    vec2 size = vec2(textureSize(texture0, 0)), place = at * size;
    ivec2 first = ivec2(floor(place - reach + 0.5)), last = ivec2(floor(place + reach - 0.5));
    vec3 sum = vec3(0.0);
    float all = 0.0;
    for (int y = first.y; y <= last.y; ++y)
    {
        for (int x = first.x; x <= last.x; ++x)
        {
            vec2 near = max(1.0 - abs(vec2(x, y) + 0.5 - place) / reach, 0.0);
            sum += texelFetch(texture0, clamp(ivec2(x, y), ivec2(0), ivec2(size) - 1), 0).rgb * near.x * near.y;
            all += near.x * near.y;
        }
    }
    return sum / all;
}

vec2 point; // a pixel of the window, in those of the texture

vec3 smoothed()
{
    vec2 size = vec2(textureSize(texture0, 0));
    if (antialias == 4)
        return averageOf(fragTexCoord, max(vec2(averaged), point) * 1.25 + 0.25);
    if (antialias == 1)
        return blurredAlong(fragTexCoord, 1.0 / size);
    // The edges are looked for in the pixels of the texture when the window shows each of them, and in those of the window when
    // it has fewer.
    vec2 px = max(point, 1.0) / size, place = fragTexCoord * size - 0.5;
    vec2 base = mix(place, floor(place + 0.01), lessThan(point, vec2(1.01))), part = max(place - base, 0.0);
    vec3 sum = vec3(0.0);
    float all = 0.0;
    for (int i = 0; i < 4; ++i)
    {
        vec2 corner = vec2(i & 1, i >> 1), near = mix(1.0 - part, part, corner);
        float weight = near.x * near.y;
        if (weight < 0.02)
            continue;
        vec2 at = (base + corner + 0.5) / size;
        sum += weight * (antialias == 2 ? followed(at, px) : reshaped(at, px));
        all += weight;
    }
    return sum / all;
}

void main()
{
    point = abs(vec2(dFdx(fragTexCoord.x), dFdy(fragTexCoord.y))) * vec2(textureSize(texture0, 0));
    vec3 colour;
    if (grid.x < 1.0 || !rebuild(colour))
        colour = antialias != 0 ? smoothed() : textureLod(texture0, fragTexCoord, 0.0).rgb;
    finalColor = vec4(pow(colour, vec3(gamma)), 1.0);
}
)";

    class HostScreen
    {
    public:
        static HostScreen &instance()
        {
            static HostScreen screen;
            return screen;
        }

        const Settings &settings() const { return m_now; }
        // The samples per pixel for the renderer, which change while the game runs.
        // Those of the settings are the most: a steady game comes first (see AutoSamples).
        int samples() const { return m_now.samples == 0 ? m_auto.samples() : std::min(samplesFor(m_now, 0), m_auto.samples()); }

        // The folders whose files take the place of those of the disc that have the same path: the game in the language of the
        // settings, if there is one (PS2X_LANGUAGES is a folder with one for each language, "es", "fr"...), and PS2X_DISC_FIXES,
        // for corrections of the game itself.
        std::vector<std::filesystem::path> discFiles() const
        {
            const auto given = [](const char *name) { const char *value = std::getenv(name); return std::filesystem::path(value != nullptr ? value : ""); };
            std::filesystem::path language = given("PS2X_LANGUAGES");
            if (!language.empty())
                language /= kLanguageCodes[static_cast<size_t>(m_language)];
            std::vector<std::filesystem::path> found;
            std::error_code error;
            // Some corrections depend on how many pictures there are per second: those are in a folder with that number. And the modules
            // that use memory that only this IOP has are in "modules": apart, because a version without it could not run them.
            std::filesystem::path fixes = given("PS2X_DISC_FIXES");
            const std::filesystem::path modules = fixes.empty() ? fixes : fixes / "modules";
            if (const std::filesystem::path forPace = fixes / std::to_string(m_now.pictures); !fixes.empty() && std::filesystem::is_directory(forPace, error))
                fixes = forPace;
            for (const std::filesystem::path &folder : {language, modules, fixes})
            {
                if (!folder.empty() && std::filesystem::is_directory(folder, error))
                    found.push_back(std::filesystem::absolute(folder, error));
            }
            const bool ours = !language.empty() && std::filesystem::is_directory(language, error);
            textsTranslated.store(ours, std::memory_order_relaxed);
            pauseExitName.store(translated("QUIT", ours ? m_language : Language::English), std::memory_order_relaxed);
            return found;
        }

        // Once there are a window and a sound device.
        void start()
        {
            m_shader = LoadShaderFromMemory(nullptr, kPictureShader);
            m_gridAt = GetShaderLocation(m_shader, "grid");
            m_antialiasAt = GetShaderLocation(m_shader, "antialias");
            m_averagedAt = GetShaderLocation(m_shader, "averaged");
            m_gammaAt = GetShaderLocation(m_shader, "gamma");
            m_title = systemFont("georgiab.ttf");
            m_text = systemFont("segoeui.ttf");
            m_bold = systemFont("segoeuib.ttf");
            applyWindow();
            applyRest();
            if (!m_unseen)
                show();
        }

        // What is seen of the window.
        int width() const { return GetScreenWidth(); }
        int height() const { return std::min(GetScreenHeight(), m_rowsSeen); }

        // Whether the player has chosen to close the game.
        bool closes() const { return m_menu.closes(); }

        // The renderer that the resolution belongs to, or nullptr before it goes away.
        void attach(ps2gs::GpuRenderer *renderer)
        {
            m_renderer = renderer;
            if (renderer != nullptr)
                renderer->setSharpArt(m_now.cleanMenus != 0);
            m_samplesSet = samples();
            m_nativeSet = {};
        }

        // Once per frame of the window: its keys, and with them those of the game. `paused`: the game shows its pause menu;
        // `vblank`: how many it has seen.
        void update(bool paused, uint64_t vblank)
        {
            m_vblank = vblank;
            if (paused && m_pausedAt < 0.0)
                m_pausedAt = GetTime();
            measure();
            const Settings before = m_now;
            if (m_page.isOpen())
            {
                if (m_page.step(readKeysInput(), m_keys))
                    save();
            }
            else
            {
                const PauseWish wish = pauseWish.exchange(PauseWish::None, std::memory_order_relaxed);
                if (wish == PauseWish::SaveInMission)
                {
                    m_told = "The game cannot be saved during a mission.";
                    m_noteUntil = GetTime() + 3.0;
                }
                // The key only in the pause: nobody is asked, and it is next to the one of the full screen.
                if (wish == PauseWish::Exit || ((paused || m_menu.isOpen()) && IsKeyPressed(KEY_F12) && !m_keys.uses(KEY_F12)))
                    m_menu.close();
                else
                    m_menu.step(readMenuInput(paused), m_now);
                if (m_menu.takeKeys())
                    m_page.open();
                readKeys();
            }
            menuOpen.store(m_menu.isOpen(), std::memory_order_relaxed);
            if (!(m_now == before))
            {
                for (const SettingRow &row : kSettingRows)
                {
                    if (m_now.*row.field != before.*row.field)
                        m_saved.*row.field = m_now.*row.field;
                }
                if (m_now.samples != before.samples || m_now.antialias != before.antialias)
                    m_saved.samplesKept = 0;
                save();
                if (m_now.fullscreen != before.fullscreen || m_now.windowHeight != before.windowHeight)
                    applyWindow();
                applyRest();
            }
            if (m_renderer != nullptr && samples() != m_samplesSet)
            {
                m_samplesSet = samples();
                m_renderer->setSamples(static_cast<uint32_t>(m_samplesSet));
                std::fprintf(stderr, "[gs] %d samples per pixel\n", m_samplesSet);
            }
            pollKeyboardMouse(m_keys);
            dressButtons();
        }

        // Refreshes for each picture; 0 when they do not go into each other.
        int refreshesForEach() const
        {
            static const bool s_newest = std::getenv("PS2X_PICTURE_LINE") != nullptr && std::getenv("PS2X_PICTURE_LINE")[0] == '0'; // to compare
            return s_newest ? 0 : ps2_host::refreshesForEach(m_turnsMeasured > 0.0 ? m_turnsMeasured : m_refreshes, refreshRate.load(std::memory_order_relaxed));
        }

        // Everything the window shows, on a surface of this size.
        // `number` changes with every new picture of the game.
        // `number` changes when there may be something else in the picture, and `flips` when the game has put a new one up.
        void draw(const Texture2D &picture, uint64_t number, uint64_t flips, const Rectangle &from, float aspect, float width, float height, bool paused)
        {
            const float tall = std::min(height, width / aspect), wide = tall * aspect;
            const Rectangle to{(width - wide) * 0.5f, (height - tall) * 0.5f, wide, tall};
            if (!m_shooting)
                chooseNative(static_cast<int>(wide + 0.5f), static_cast<int>(tall + 0.5f));
            // Each picture is put together once, however often the window shows it. (A shot is taken from what was made for the window.)
            const int across = static_cast<int>(width), down = static_cast<int>(height);
            if (!m_shooting && (number != m_treated || across != m_ready.texture.width || down != m_ready.texture.height))
            {
                if (across != m_ready.texture.width || down != m_ready.texture.height)
                {
                    if (m_ready.id != 0u)
                        UnloadRenderTexture(m_ready);
                    m_ready = LoadRenderTexture(across, down);
                }
                const bool moving = m_now.motionBlur != 0 && m_motion.usable();
                const bool another = flips != m_flips;
                if (another)
                    m_shown.arrived(GetTime(), flips - m_flips);
                m_flips = flips;
                BeginTextureMode(moving ? m_motion.next(across, down, another) : m_ready);
                m_times.begin(GlTimes::kPicture);
                ClearBackground(BLACK);
                drawPicture(picture, from, to);
                EndTextureMode();
                m_times.end();
                if (moving)
                {
                    static constexpr double kTrails[4] = {0.0, 0.006, 0.011, 0.017}; // seconds: the last one is all the time that a picture lasts at 60
                    if (another)
                    {
                        m_times.begin(GlTimes::kMovement);
                        m_motion.arrived(GetTime(), !paused, sceneCameras().at(number));
                        m_times.end();
                    }
                    BeginTextureMode(m_ready);
                    m_times.begin(GlTimes::kTrails);
                    m_motion.draw(GetTime(), width, height, false, kTrails[std::clamp(m_now.motionBlur, 0, 3)]);
                    EndTextureMode();
                    m_times.end();
                }
                else
                    m_motion.forget();
                m_treated = number;
            }
            rlDrawRenderBatchActive();
            m_times.begin(GlTimes::kWindow);
            rlDisableColorBlend();
            DrawTexturePro(m_ready.texture, Rectangle{0.0f, 0.0f, static_cast<float>(m_ready.texture.width), -static_cast<float>(m_ready.texture.height)},
                           Rectangle{0.0f, 0.0f, width, height}, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
            rlDrawRenderBatchActive();
            rlEnableColorBlend();
            drawRates();
            if (m_page.isOpen())
                drawKeys(width, height);
            else if (m_menu.isOpen())
                drawMenu(width, height);
            else if (paused)
                drawHint(width, height);
            else if (m_help)
                drawHelp(width, height);
            if (!m_menu.isOpen() && GetTime() < m_noteUntil)
                drawNote(width, height);
            rlDrawRenderBatchActive();
            m_times.end();
            m_times.tell(GetTime());
        }

        // Tells the renderer to draw at the size that the picture has in the window, if that is the way.
        void chooseNative(int wide, int tall)
        {
            const std::array<int, 3> wanted = m_now.native != 0 ? std::array<int, 3>{wide, tall, nativeSamplesFor(m_now)} : std::array<int, 3>{};
            if (m_renderer == nullptr || wanted == m_nativeSet || (m_now.native != 0 && (wide < 64 || tall < 64)))
                return;
            m_nativeSet = wanted;
            m_renderer->setNative(static_cast<uint32_t>(wanted[0]), static_cast<uint32_t>(wanted[1]), static_cast<uint32_t>(wanted[2]));
        }

        void drawPicture(const Texture2D &picture, const Rectangle &from, const Rectangle &to)
        {
            const bool shaded = IsShaderValid(m_shader);
            if (shaded)
            {
                // The console has no picture as wide as 1000: a wider one has two or four pixels for each of its own.
                const bool native = m_renderer != nullptr && m_renderer->drawsNatively();
                const float scale = native ? 1.0f : picture.width >= 2000 ? 4.0f : picture.width >= 1000 ? 2.0f : 1.0f;
                // With eight samples half of the pixels were guessed from their neighbours: the average has to reach further.
                const float averaged = std::max(averagedPixels(m_now, scale), !native && m_samplesSet == 8 ? 1.4f : 1.0f);
                const bool clean = m_now.cleanMenus != 0 && scale > 1.0f;
                const float grid[2] = {clean ? static_cast<float>(picture.width) / scale : 0.0f, clean ? static_cast<float>(picture.height) / scale : 0.0f};
                const float gamma = 100.0f / static_cast<float>(m_now.brightness);
                SetShaderValue(m_shader, m_gridAt, grid, SHADER_UNIFORM_VEC2);
                SetShaderValue(m_shader, m_antialiasAt, &m_now.antialias, SHADER_UNIFORM_INT);
                SetShaderValue(m_shader, m_averagedAt, &averaged, SHADER_UNIFORM_FLOAT);
                SetShaderValue(m_shader, m_gammaAt, &gamma, SHADER_UNIFORM_FLOAT);
                BeginShaderMode(m_shader);
            }
            DrawTexturePro(picture, from, to, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
            if (shaded)
                EndShaderMode();
        }

        // Once for each turn of the window: how long, in seconds, it took to get the picture, to draw, and to hand the result over and wait
        // for the next refresh. With PS2X_GFX_STATS, a [shown] line every five seconds.
        // `age`: how long after having been drawn the picture was on the screen, if it is known.
        void turned(double taking, double drawing, double swapping, double age)
        {
            static const bool s_stats = std::getenv("PS2X_GFX_STATS") != nullptr;
            m_awake.keep(IsWindowFocused() && !IsWindowHidden());
            ++m_shown.turns;
            m_shown.away += IsWindowFocused() ? 0u : 1u;
            m_shown.taking += taking;
            m_shown.drawing += drawing;
            m_shown.swapping += swapping;
            if (age >= 0.0)
            {
                m_shown.age += age;
                ++m_shown.aged;
            }
            const double now = GetTime(), seconds = now - m_shown.told;
            // What the monitor is said to do is not always what the window gets.
            ++m_turnsCounted;
            if (now - m_countedFrom >= 1.0)
            {
                if (now - m_countedFrom < 1.2) // nothing held it up
                    m_turnsMeasured = m_turnsCounted / (now - m_countedFrom);
                m_turnsCounted = 0;
                m_countedFrom = now;
            }
            if (seconds < 5.0)
                return;
            if (s_stats)
                std::fprintf(stderr, "[shown] each second: %.0f turns, %.1f new pictures, %.1f never shown; the longest one, %.0f ms; ms taking %.0f, drawing %.0f, handing over %.0f; %.0f%% behind another window; "
                                     "%.1f ms from drawn to seen\n",
                             m_shown.turns / seconds, m_shown.pictures / seconds, m_shown.lost / seconds, m_shown.longest * 1000.0, m_shown.taking * 1000.0 / seconds,
                             m_shown.drawing * 1000.0 / seconds, m_shown.swapping * 1000.0 / seconds, m_shown.away * 100.0 / m_shown.turns,
                             m_shown.aged != 0u ? m_shown.age * 1000.0 / m_shown.aged : 0.0);
            m_shown = Shown{.told = now, .last = m_shown.last};
        }

        // PS2X_WINDOW_SHOT="prefix;moment;moment..." saves what the window shows then, at 2560x1440. A hidden window cannot be
        // photographed from outside.
        template <class Draw>
        void takeShots(Draw &&drawAll)
        {
            if (m_nextShot >= m_shots.size() || !reached(m_shots[m_nextShot]))
            {
                // The files take longer than a picture of the game: they wait for a pause between the shots.
                if (!m_taken.empty() && (m_nextShot >= m_shots.size() || GetTime() - m_takenAt > 0.5))
                {
                    for (auto &[name, image] : m_taken)
                    {
                        ImageFlipVertical(&image);
                        ExportImage(image, name.c_str());
                        UnloadImage(image);
                    }
                    m_taken.clear();
                }
                return;
            }
            constexpr int kWidth = 2560, kHeight = 1440;
            const RenderTexture2D target = LoadRenderTexture(kWidth, kHeight);
            BeginTextureMode(target);
            ClearBackground(BLACK);
            m_shooting = true;
            drawAll(static_cast<float>(kWidth), static_cast<float>(kHeight));
            m_shooting = false;
            EndTextureMode();
            m_taken.emplace_back(m_shotPrefix + "_" + std::to_string(++m_nextShot) + ".png", LoadImageFromTexture(target.texture));
            m_takenAt = GetTime();
            const SceneCamera from = sceneCameras().at(m_treated);
            std::fprintf(stderr, "[shot] %s %llu", m_taken.back().first.c_str(), static_cast<unsigned long long>(m_treated));
            for (const Vector &v : {from.right, from.up, from.at, from.position})
                std::fprintf(stderr, " %.6f %.6f %.6f", v[0], v[1], v[2]);
            std::fprintf(stderr, " %.6f %.6f %.3f %s\n", from.window[0], from.window[1], from.floor, from.known ? "known" : "unknown");
            UnloadRenderTexture(target);
        }

    private:
        // A moment of a scripted run: a second of it, "t" and a vblank of the game, or "p" and the seconds since it first paused.
        struct Moment
        {
            char of = ' ';
            double at = 0.0;
        };

        static Moment momentFrom(const std::string &text)
        {
            const bool named = !text.empty() && (text[0] == 't' || text[0] == 'p');
            return {named ? text[0] : ' ', std::atof(text.c_str() + (named ? 1 : 0))};
        }

        bool reached(const Moment &moment) const
        {
            if (moment.of == 't')
                return static_cast<double>(m_vblank) >= moment.at;
            if (moment.of == 'p')
                return m_pausedAt >= 0.0 && GetTime() - m_pausedAt >= moment.at;
            return GetTime() >= moment.at;
        }

        // Where the rows of a panel are, in a window laid out as if it had 1080 lines.
        struct Layout
        {
            float unit;
            Rectangle panel;
            int rows, apart; // the rows from `apart` on are set off from the others
            float step;      // from a row to the next

            Rectangle row(int index) const
            {
                const float gap = index >= apart ? 12.0f : 0.0f;
                return {panel.x + 28.0f * unit, panel.y + (kFirstRow + step * static_cast<float>(index) + gap) * unit, panel.width - 56.0f * unit, (step - 2.0f) * unit};
            }

            float below() const { return panel.y + (kFirstRow + step * static_cast<float>(rows) + 24.0f) * unit; }

            int rowAt(Vector2 point) const
            {
                for (int i = 0; i < rows; ++i)
                {
                    if (CheckCollisionPointRec(point, row(i)))
                        return i;
                }
                return -1;
            }

            // The two keys of an action, in its row.
            Rectangle place(int index, int which) const
            {
                const Rectangle at = row(index);
                return {at.x + (520.0f + 272.0f * static_cast<float>(which)) * unit, at.y, 264.0f * unit, at.height};
            }
        };

        static Layout layoutFor(float width, float height, int rows, int apart, float step, float footer)
        {
            const float unit = std::min(height / 1080.0f, width / 1240.0f), tall = kFirstRow + step * static_cast<float>(rows) + 24.0f + footer;
            return {unit, {(width - 1120.0f * unit) * 0.5f, (height - tall * unit) * 0.5f, 1120.0f * unit, tall * unit}, rows, apart, step};
        }

        static Layout menuLayout(float width, float height) { return layoutFor(width, height, SettingsMenu::kRows, SettingsMenu::kKeys, 41.0f, 98.0f); }
        static Layout keysLayout(float width, float height) { return layoutFor(width, height, KeysPage::kRows, KeysPage::kUsual, 35.0f, 58.0f); }

        // A font of Windows with the letters of western Europe, or raylib's when it is not there.
        static Font systemFont(const char *name)
        {
            std::vector<int> letters;
            for (int c = 0x20; c < 0x100; ++c)
                letters.push_back(c);
            for (int c = 0x2190; c <= 0x2193; ++c) // arrows
                letters.push_back(c);
            const char *windows = std::getenv("WINDIR");
            const std::string path = std::string(windows != nullptr ? windows : "C:\\Windows") + "\\Fonts\\" + name;
            if (!FileExists(path.c_str()))
                return GetFontDefault();
            Font font = LoadFontEx(path.c_str(), 64, letters.data(), static_cast<int>(letters.size()));
            GenTextureMipmaps(&font.texture);
            SetTextureFilter(font.texture, TEXTURE_FILTER_TRILINEAR);
            return font;
        }

        HostScreen()
        {
            const char *file = std::getenv("PS2X_SETTINGS");
            m_file = file != nullptr ? file : "ps2x_settings.txt";
            std::ifstream in(m_file, std::ios::binary);
            const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
            m_saved = readSettings(text);
            m_keys = KeyBindings::read(text);
            m_now = m_saved;
#ifdef _WIN32
            m_ofWindows = languageOfWindows(GetUserDefaultUILanguage());
#endif
            // What a variable of the environment asks for is only for this run.
            const auto number = [](const char *name, auto &&use)
            {
                if (const char *text = std::getenv(name))
                    use(std::atof(text));
            };
            number("PS2X_GS_SSAA", [this](double v) { m_now.samples = v >= 16.0 ? 16 : v >= 8.0 ? 8 : v >= 4.0 ? 4 : v >= 2.0 ? 2 : 1; });
            number("PS2X_GS_NATIVE", [this](double v) { m_now.native = v != 0.0; });
            number("PS2X_FPS", [this](double v) { m_now.pictures = std::clamp(static_cast<int>(v), 30, 240); });
            number("PS2X_MOTION_BLUR", [this](double v) { m_now.motionBlur = std::clamp(static_cast<int>(v), 0, 3); });
            number("PS2X_DRAW_DISTANCE", [this](double v) { m_now.drawDistance = v <= 0.0 ? 0 : std::clamp(static_cast<int>(v), 100, 400); });
            number("PS2X_FAR_BLUR", [this](double v) { m_now.farBlur = v != 0.0; });
            number("PS2X_ANTIALIAS", [this](double v) { m_now.antialias = std::clamp(static_cast<int>(v), 0, static_cast<int>(kSupersampling)); });
            number("PS2X_LANGUAGE", [this](double v) { m_now.language = std::clamp(static_cast<int>(v), 0, static_cast<int>(kLanguages)); });
            number("PS2X_FULLSCREEN", [this](double v) { m_now.fullscreen = v != 0.0; });
            number("PS2X_SHOW_FPS", [this](double v) { m_now.showRates = v != 0.0; });
            number("PS2X_MUTE", [this](double) { m_now.volume = 0; });
            number("PS2X_MOUSE_SPEED", [this](double v) { m_now.mouseSpeed = std::clamp(static_cast<int>(v * 100.0), 20, 400); });
            number("PS2X_MOUSE_INVERT_Y", [this](double) { m_now.mouseInvertY = 1; });
            number("PS2X_AUTO_SAMPLES", [this](double v) { m_mostOnItsOwn = v >= 16.0 ? 16 : AutoSamples::kBig; }); // what the automatic size tries first
            number("PS2X_EE_SPEED", [this](double v) { m_eeSpeed = v >= 8.0 ? 3u : v >= 4.0 ? 2u : v >= 2.0 ? 1u : 0u; });
            applyRest(); // the game may start before there is a window

            if (const char *shots = std::getenv("PS2X_WINDOW_SHOT"))
            {
                const std::vector<std::string> parts = split(shots, ';');
                m_shotPrefix = parts.front();
                for (size_t i = 1u; i < parts.size(); ++i)
                    m_shots.push_back(momentFrom(parts[i]));
            }
            // PS2X_MENU_SCRIPT="moment:what;..." plays the menu in a scripted run: open, up, down, left, right, ok, back, clear, key and
            // its number, or a line of the file of the settings.
            if (const char *script = std::getenv("PS2X_MENU_SCRIPT"))
            {
                for (const std::string &part : split(script, ';'))
                {
                    const size_t colon = part.find(':');
                    if (colon != std::string::npos)
                        m_script.push_back({momentFrom(part), part.substr(colon + 1u)});
                }
            }
        }

        static std::vector<std::string> split(const std::string &text, char at)
        {
            std::vector<std::string> parts(1u);
            for (const char c : text)
            {
                if (c == at)
                    parts.emplace_back();
                else
                    parts.back() += c;
            }
            return parts;
        }

        void save() const
        {
            std::ofstream(m_file, std::ios::binary | std::ios::trunc) << writeSettings(m_saved) << m_keys.write();
        }

        // Every second, what the player gets; when the size of the picture is automatic, whether the graphics card keeps up with it.
        void measure()
        {
            const auto now = std::chrono::steady_clock::now();
            const double elapsed = std::chrono::duration<double>(now - m_sampled).count();
            if (elapsed < 1.0)
                return;
            m_sampled = now;
            m_rates = ps2perf::frameRate().sample(elapsed);
            const double waited = m_renderer != nullptr ? m_renderer->secondsWaitingForGpu() : 0.0;
            const double worked = m_renderer != nullptr ? m_renderer->secondsOfGpu() : 0.0;
            const bool native = m_renderer != nullptr && m_renderer->drawsNatively(); // there the size is that of the window
            if (m_renderer != nullptr && !native && m_auto.step(elapsed, m_rates.picturesPerSecond, static_cast<double>(m_now.pictures), (waited - m_waited) / elapsed, (worked - m_worked) / elapsed) &&
                m_now.samples == m_saved.samples)
            {
                m_saved.samplesKept = m_auto.samples();
                save();
            }
            m_waited = waited;
            m_worked = worked;
        }

        // The window goes with the refreshes of the monitor, so that every picture is seen as soon as it can be and as long as the
        // others. The limit is for a driver that does not wait for them.
        void applyPace()
        {
            // PS2X_WINDOW_AWAY=1: a hidden window with the refreshes of the monitor.
            static const bool s_away = m_unseen && std::getenv("PS2X_WINDOW_AWAY") != nullptr &&
                                       placeInCorner(GetWindowHandle(), GetScreenWidth(), GetScreenHeight(), GetMonitorWidth(0), GetMonitorHeight(0));
            if (!m_unseen || s_away)
                SetWindowState(FLAG_VSYNC_HINT);
            const char *const refreshes = std::getenv("PS2X_WINDOW_HZ"); // for a hidden window, which has no monitor
            const bool ownPace = m_unseen && !s_away;
            m_refreshes = ownPace ? std::max(refreshes != nullptr ? std::atoi(refreshes) : 60, m_now.pictures) : std::max(60, GetMonitorRefreshRate(GetCurrentMonitor()));
            SetTargetFPS(ownPace ? m_refreshes : m_refreshes + 20);
        }

        // The window is made hidden and comes out in its place, black, instead of being seen on its way there.
        static void show()
        {
            const auto black = []
            {
                BeginDrawing();
                ClearBackground(BLACK);
                EndDrawing();
            };
            black();
            ClearWindowState(FLAG_WINDOW_HIDDEN);
            black();
        }

        void applyWindow()
        {
            applyPace();
            if (m_unseen)
            {
                int across = 0, down = 0; // PS2X_WINDOW_SIZE="2560x1440": that of a hidden window
                if (const char *const size = std::getenv("PS2X_WINDOW_SIZE"); size != nullptr && std::sscanf(size, "%dx%d", &across, &down) == 2 && across >= 320 && down >= 240)
                    SetWindowSize(across, down);
                return;
            }
            const bool whole = m_now.fullscreen != kInWindow;
            if (IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE) != whole)
            {
                ToggleBorderlessWindowed();
                ClearWindowState(FLAG_WINDOW_TOPMOST); // raylib keeps it over every other window otherwise
            }
            const int monitor = GetCurrentMonitor();
            const Vector2 corner = GetMonitorPosition(monitor);
            const int across = GetMonitorWidth(monitor), down = GetMonitorHeight(monitor);
            m_rowsSeen = whole ? down : std::numeric_limits<int>::max();
            if (whole)
            {
                m_wholeScreen = m_now.fullscreen;
                SetWindowSize(across, rowsOfWindow(m_now.fullscreen, down));
                return;
            }
            const int height = std::min({m_now.windowHeight, down, across * 9 / 16}), width = height * 16 / 9;
            SetWindowSize(width, height);
            SetWindowPosition(static_cast<int>(corner.x) + (across - width) / 2, static_cast<int>(corner.y) + std::max((down - height) / 2, 30));
        }

        void applyRest()
        {
            if (m_unseen)
            {
                if (m_now.pictures > 60 && std::getenv("PS2X_GFX_STATS") != nullptr)
                    std::fprintf(stderr, "[monitor] another rate for %d pictures a second: %s\n", m_now.pictures, m_monitor.match(GetWindowHandle(), m_now.pictures, true) ? "yes" : "not needed, or there is none");
            }
            else if (m_monitor.match(GetWindowHandle(), picturesForMonitor(m_now)))
                applyPace();
            vblanksPerPicture.store(m_now.pictures == 30 ? 2 : 1, std::memory_order_relaxed);
            refreshWanted.store(static_cast<uint32_t>(std::max(m_now.pictures, 60)), std::memory_order_relaxed);
            eeSpeedWanted.store(m_eeSpeed, std::memory_order_relaxed);
            farBlur.store(m_now.farBlur != 0, std::memory_order_relaxed);
            if (m_renderer != nullptr)
                m_renderer->setSharpArt(m_now.cleanMenus != 0);
            drawDistance.store(m_now.drawDistance, std::memory_order_relaxed);
            if (const int most = m_now.samples == 0 ? m_mostOnItsOwn : std::max(samplesFor(m_now, 0), AutoSamples::kSmall); most != m_most)
            {
                // What kept up the last time is for when the game opens; a new choice begins at the top.
                m_auto = AutoSamples(most, m_most == 0 && m_now.samples == m_saved.samples ? m_saved.samplesKept : 0);
                m_most = most;
            }
            mouseSpeed.store(static_cast<float>(m_now.mouseSpeed) / 100.0f, std::memory_order_relaxed);
            mouseInvertY.store(m_now.mouseInvertY != 0, std::memory_order_relaxed);
            m_language = languageOf(m_now.language, m_ofWindows);
            if (IsAudioDeviceReady())
                SetMasterVolume(static_cast<float>(m_now.volume) / 100.0f);
        }

        // The keys that change a setting without the menu. What they did is told for a moment.
        void readKeys()
        {
            const auto next = [this](int key, int Settings::*field)
            {
                if (!IsKeyPressed(key))
                    return;
                for (const SettingRow &row : kSettingRows)
                {
                    if (row.field != field)
                        continue;
                    if (row.choiceCount() != 0u)
                        changeSetting(row, m_now, 1, true);
                    note(row);
                }
            };
            next(KEY_F2, &Settings::showRates);
            next(KEY_F3, &Settings::pictures);
            next(KEY_F5, &Settings::antialias);
            next(KEY_F6, &Settings::farBlur);
            next(KEY_F7, &Settings::motionBlur);
            if (IsKeyPressed(KEY_F4))
                m_help = !m_help;
            if (IsKeyPressed(KEY_F11))
            {
                m_now.fullscreen = displayAfterF11(m_now.fullscreen, m_wholeScreen);
                tell(&Settings::fullscreen);
            }
            if (IsKeyPressed(KEY_F9))
            {
                const int volume = m_now.volume;
                m_now.volume = volume != 0 ? 0 : m_volumeBefore;
                m_volumeBefore = volume != 0 ? volume : 100;
                next(KEY_F9, &Settings::volume);
            }
            const auto spare = [this](int key) { return IsKeyPressed(key) && !m_keys.uses(key); };
            const int faster = (spare(KEY_KP_ADD) || spare(KEY_EQUAL)) - (spare(KEY_KP_SUBTRACT) || spare(KEY_MINUS));
            if (faster != 0 && !m_menu.isOpen())
            {
                m_now.mouseSpeed = std::clamp(m_now.mouseSpeed + 10 * faster, 20, 400);
                tell(&Settings::mouseSpeed);
            }
        }

        void tell(int Settings::*field)
        {
            for (const SettingRow &row : kSettingRows)
            {
                if (row.field == field)
                    note(row);
            }
        }

        void note(const SettingRow &row)
        {
            m_note = &row;
            m_told = nullptr;
            m_noteUntil = GetTime() + 2.0;
        }

        // What a scripted run does now, or an empty text.
        std::string scripted()
        {
            return m_nextLine < m_script.size() && reached(m_script[m_nextLine].first) ? m_script[m_nextLine++].second : std::string();
        }

        static bool pad(int button) { return !IsWindowHidden() && IsGamepadAvailable(0) && IsGamepadButtonPressed(0, button); }
        static bool key(int one, int other) { return IsKeyPressed(one) || IsKeyPressedRepeat(one) || IsKeyPressed(other) || IsKeyPressedRepeat(other); }

        MenuInput readMenuInput(bool paused)
        {
            MenuInput input;
            if (const std::string what = scripted(); !what.empty())
            {
                m_now = readSettings(what, m_now);
                input.toggle = what == "open";
                input.accept = what == "ok";
                input.back = what == "back";
                input.move = (what == "down") - (what == "up");
                input.change = (what == "right") - (what == "left");
                return input;
            }
            if (IsKeyPressed(KEY_F10) || ((paused || m_menu.isOpen()) && (IsKeyPressed(KEY_TAB) || pad(GAMEPAD_BUTTON_MIDDLE_LEFT))))
                input.toggle = true;
            if (!m_menu.isOpen())
                return input;
            input.move = (key(KEY_DOWN, KEY_S) || pad(GAMEPAD_BUTTON_LEFT_FACE_DOWN)) - (key(KEY_UP, KEY_W) || pad(GAMEPAD_BUTTON_LEFT_FACE_UP));
            input.change = (key(KEY_RIGHT, KEY_D) || pad(GAMEPAD_BUTTON_LEFT_FACE_RIGHT)) - (key(KEY_LEFT, KEY_A) || pad(GAMEPAD_BUTTON_LEFT_FACE_LEFT));
            input.accept = IsKeyPressed(KEY_ENTER) || IsKeyPressed(KEY_KP_ENTER) || IsKeyPressed(KEY_SPACE) || pad(GAMEPAD_BUTTON_RIGHT_FACE_DOWN);
            input.back = IsKeyPressed(KEY_ESCAPE) || IsKeyPressed(KEY_BACKSPACE) || pad(GAMEPAD_BUTTON_RIGHT_FACE_RIGHT) || pad(GAMEPAD_BUTTON_MIDDLE_RIGHT);

            const Layout layout = menuLayout(static_cast<float>(width()), static_cast<float>(height()));
            const Vector2 pointer = GetMousePosition(), motion = GetMouseDelta();
            const int row = layout.rowAt(pointer);
            const bool click = IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
            const float wheel = GetMouseWheelMove();
            if (row < 0)
                return input;
            if (motion.x != 0.0f || motion.y != 0.0f || click || wheel != 0.0f)
                input.pointAt = row;
            if (wheel != 0.0f)
                input.change = wheel > 0.0f ? 1 : -1;
            if (click)
            {
                const Rectangle at = layout.row(row);
                if (row < SettingsMenu::kKeys && pointer.x > at.x + kValueAt * layout.unit && pointer.x < at.x + (kValueAt + 60.0f) * layout.unit)
                    input.change = -1; // the arrow to the left of the value
                else
                    input.accept = true;
            }
            return input;
        }

        KeysPageInput readKeysInput()
        {
            KeysPageInput input;
            if (const std::string what = scripted(); !what.empty())
            {
                input.accept = what == "ok";
                input.back = what == "back";
                input.clear = what == "clear";
                input.move = (what == "down") - (what == "up");
                input.change = (what == "right") - (what == "left");
                input.pressed = what.rfind("key", 0u) == 0u ? std::atoi(what.c_str() + 3u) : key_code::kNone;
                return input;
            }
            const float wheel = GetMouseWheelMove();
            if (m_page.isWaiting())
            {
                input.pressed = GetKeyPressed();
                for (int button = MOUSE_BUTTON_LEFT; button <= MOUSE_BUTTON_BACK; ++button)
                {
                    if (IsMouseButtonPressed(button))
                        input.pressed = key_code::kMouse + button;
                }
                if (wheel != 0.0f)
                    input.pressed = wheel > 0.0f ? key_code::kWheelUp : key_code::kWheelDown;
                if (pad(GAMEPAD_BUTTON_RIGHT_FACE_RIGHT))
                    input.pressed = key_code::kFirstFunctionKey; // which gives up
                return input;
            }
            input.move = (key(KEY_DOWN, KEY_S) || pad(GAMEPAD_BUTTON_LEFT_FACE_DOWN)) - (key(KEY_UP, KEY_W) || pad(GAMEPAD_BUTTON_LEFT_FACE_UP));
            input.change = (key(KEY_RIGHT, KEY_D) || pad(GAMEPAD_BUTTON_LEFT_FACE_RIGHT)) - (key(KEY_LEFT, KEY_A) || pad(GAMEPAD_BUTTON_LEFT_FACE_LEFT));
            input.accept = IsKeyPressed(KEY_ENTER) || IsKeyPressed(KEY_KP_ENTER) || IsKeyPressed(KEY_SPACE) || pad(GAMEPAD_BUTTON_RIGHT_FACE_DOWN);
            input.back = IsKeyPressed(KEY_ESCAPE) || IsKeyPressed(KEY_BACKSPACE) || pad(GAMEPAD_BUTTON_RIGHT_FACE_RIGHT) || pad(GAMEPAD_BUTTON_MIDDLE_RIGHT);
            input.clear = IsKeyPressed(KEY_DELETE) || pad(GAMEPAD_BUTTON_RIGHT_FACE_LEFT);

            const Layout layout = keysLayout(static_cast<float>(width()), static_cast<float>(height()));
            const Vector2 pointer = GetMousePosition(), motion = GetMouseDelta();
            const bool click = IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
            if (wheel != 0.0f)
                input.move = wheel > 0.0f ? -1 : 1;
            else if (const int row = layout.rowAt(pointer); row >= 0 && (motion.x != 0.0f || motion.y != 0.0f || click))
            {
                input.pointAt = row;
                if (row < KeysPage::kUsual)
                    input.pointPlace = pointer.x >= layout.place(row, 1).x ? 1 : 0;
                input.accept = input.accept || click;
            }
            return input;
        }

        const char *say(const char *english) const { return translated(english, m_language); }

        // What the keyboard calls a key: the names of the letters are those of its layout.
        std::string nameOf(int code) const
        {
            const std::string name = keyName(code);
            if (!name.empty())
                return say(name.c_str());
#ifdef PLATFORM_DESKTOP
            if (const char *letter = GetKeyName(code); letter != nullptr && letter[0] != '\0')
            {
                std::string text = letter;
                for (size_t i = 0u; i < text.size(); ++i)
                {
                    unsigned char &c = reinterpret_cast<unsigned char &>(text[i]);
                    if ((c >= 'a' && c <= 'z') || (i > 0u && static_cast<unsigned char>(text[i - 1u]) == 0xC3u && c >= 0xA0u && c <= 0xBEu && c != 0xB7u))
                        c = static_cast<unsigned char>(c - 0x20u);
                }
                return text;
            }
#endif
            return code > 0x20 && code < 0x7F ? std::string(1u, static_cast<char>(code)) : "#" + std::to_string(code);
        }

        // As the keys themselves have it written, where there is little room.
        std::string shortNameOf(int code) const
        {
            switch (code)
            {
            case ' ': return KeyPainter::kSpaceBar;
            case key_code::kEscape: return "Esc";
            case key_code::kEnter:
            case key_code::kKeypadEnter: return "Enter";
            case key_code::kLeftShift:
            case 344: return "Shift";
            case key_code::kLeftControl:
            case 345: return "Ctrl";
            case 342: return "Alt";
            case 346: return "AltGr";
            default: return code > key_code::kMouse + 2 && code < key_code::kWheelUp ? "M" + std::to_string(code - key_code::kMouse + 1) : nameOf(code);
            }
        }

        Cover coverOf(const std::string &text, int height) const
        {
            const Image image = ImageTextEx(m_bold, text.c_str(), static_cast<float>(height), 0.0f, WHITE);
            Color *const points = LoadImageColors(image);
            Cover cover{image.width, image.height, {}};
            cover.points.reserve(static_cast<size_t>(image.width) * static_cast<size_t>(image.height));
            for (int i = 0; i < image.width * image.height; ++i)
                cover.points.push_back(points[i].a);
            UnloadImageColors(points);
            UnloadImage(image);
            return cover;
        }

        // What to press for a button of the console. False when nothing does what it does.
        bool paintButton(KeyPainter &painter, int button) const
        {
            const auto codeOf = [this](PadAction action) { return m_keys.of(action)[0] != key_code::kNone ? m_keys.of(action)[0] : m_keys.of(action)[1]; };
            if (button == kRightStick)
            {
                painter.mouse(5);
                return true;
            }
            if (button == kLeftStick)
            {
                painter.key(0.335f, 0.12f, 0.665f, 0.48f, shortNameOf(codeOf(PadAction::Forward)));
                painter.key(0.0f, 0.5f, 0.33f, 0.86f, shortNameOf(codeOf(PadAction::Leftward)));
                painter.key(0.335f, 0.5f, 0.665f, 0.86f, shortNameOf(codeOf(PadAction::Backward)));
                painter.key(0.67f, 0.5f, 1.0f, 0.86f, shortNameOf(codeOf(PadAction::Rightward)));
                return true;
            }
            const int code = codeOf(static_cast<PadAction>(button));
            if (code == key_code::kNone)
                return false;
            if (code == key_code::kWheelUp || code == key_code::kWheelDown)
                painter.mouse(code == key_code::kWheelUp ? 3 : 4);
            else if (code >= key_code::kMouse && code <= key_code::kMouse + 2)
                painter.mouse(code - key_code::kMouse);
            else
                painter.key(0.02f, 0.02f, 0.98f, 0.98f, shortNameOf(code));
            return true;
        }

        // The buttons that the game draws become the keys that do the same, or go back to those of the console, when something changes that.
        void dressButtons()
        {
            const bool keys = m_now.buttonPictures == 1 || (m_now.buttonPictures == 0 && !playsWithPad.load(std::memory_order_relaxed));
            const bool same = m_keyPictures.has_value() && m_paintedKeys == m_keys && m_paintedLanguage == m_language;
            if (m_renderer == nullptr || (m_dressed == keys && (same || !keys)))
                return;
            if (keys && !same)
            {
                m_keyPictures.emplace();
                for (const ButtonTexture &texture : kButtonTextures)
                {
                    KeyPainter painter(128, [this](const std::string &text, int height) { return coverOf(text, height); });
                    if (paintButton(painter, texture.button))
                        m_keyPictures->emplace(texture.holds, painter.within(texture.columns, texture.rows, texture.left, texture.top, texture.right, texture.bottom));
                }
                m_paintedKeys = m_keys;
                m_paintedLanguage = m_language;
            }
            m_dressed = keys;
            m_renderer->setTexturePictures(keys ? *m_keyPictures : ps2gs::TexturePictures{});
        }

        static void write(const Font &font, const std::string &text, float x, float y, float size, Color colour)
        {
            DrawTextEx(font, text.c_str(), Vector2{x, y}, size, 0.0f, colour);
        }

        static float widthOf(const Font &font, const std::string &text, float size)
        {
            return MeasureTextEx(font, text.c_str(), size, 0.0f).x;
        }

        // Within a box: smaller when it does not fit, and in the middle of its height. `align`: 0 to the left, 0.5 in the centre.
        static void writeIn(const Font &font, const std::string &text, const Rectangle &box, float size, Color colour, float align = 0.0f)
        {
            const float wide = widthOf(font, text, size);
            if (wide > box.width)
                size *= box.width / wide;
            write(font, text, box.x + (box.width - std::min(wide, box.width)) * align, box.y + (box.height - size) * 0.5f, size, colour);
        }

        static void drawPanel(const Layout &layout, float width, float height)
        {
            DrawRectangleRec(Rectangle{0.0f, 0.0f, width, height}, Fade(BLACK, 0.35f));
            DrawRectangleRounded(layout.panel, 0.03f, 8, kPaper);
            DrawRectangleRoundedLinesEx(layout.panel, 0.03f, 8, 3.0f * layout.unit, kGold);
        }

        void drawMenu(float width, float height) const
        {
            const Layout layout = menuLayout(width, height);
            const float u = layout.unit;
            const Rectangle &panel = layout.panel;
            drawPanel(layout, width, height);
            write(m_title, say("Settings"), panel.x + 44.0f * u, panel.y + 22.0f * u, 50.0f * u, kGold);

            for (int i = 0; i < SettingsMenu::kRows; ++i)
            {
                const Rectangle at = layout.row(i);
                const bool chosen = i == m_menu.selected();
                const float middle = at.y + at.height * 0.5f;
                if (chosen)
                    DrawRectangleRounded(at, 0.25f, 6, kGold);
                const Rectangle label{at.x + 18.0f * u, at.y, (kValueAt - 30.0f) * u, at.height};
                if (i >= SettingsMenu::kKeys)
                {
                    writeIn(m_text, say(i == SettingsMenu::kKeys ? "Keyboard and mouse..." : i == SettingsMenu::kRecommended ? "Recommended values"
                                        : i == SettingsMenu::kReturn ? "Return to the game" : "Close the game"),
                            label, 34.0f * u, chosen ? kPaper : kInk);
                    continue;
                }
                const SettingRow &row = kSettingRows[static_cast<size_t>(i)];
                const Color colour = chosen ? kPaper : settingApplies(row, m_now) ? kInk : kDim;
                writeIn(m_text, say(row.label), label, 34.0f * u, colour);
                const float left = at.x + kValueAt * u, right = at.x + at.width - 18.0f * u;
                writeIn(m_text, say(settingText(row, m_now).c_str()), Rectangle{left + 30.0f * u, at.y, right - left - 60.0f * u, at.height}, 34.0f * u, colour, 0.5f);
                if (row.choiceCount() == 0u)
                {
                    const float part = static_cast<float>(m_now.*row.field - row.low) / static_cast<float>(row.high - row.low);
                    const Rectangle bar{(left + right) * 0.5f - 110.0f * u, at.y + at.height - 6.0f * u, 220.0f * u, 3.0f * u};
                    DrawRectangleRec(bar, Fade(colour, 0.25f));
                    DrawRectangleRec(Rectangle{bar.x, bar.y, bar.width * part, bar.height}, colour);
                }
                if (chosen)
                {
                    const float reach = 11.0f * u, half = 10.0f * u;
                    DrawTriangle(Vector2{left + 8.0f * u, middle}, Vector2{left + 8.0f * u + reach, middle + half}, Vector2{left + 8.0f * u + reach, middle - half}, colour);
                    DrawTriangle(Vector2{right - 8.0f * u, middle}, Vector2{right - 8.0f * u - reach, middle - half}, Vector2{right - 8.0f * u - reach, middle + half}, colour);
                }
            }

            const int chosen = m_menu.selected();
            const char *help = chosen < SettingsMenu::kKeys            ? settingHelp(kSettingRows[static_cast<size_t>(chosen)], m_now)
                               : chosen == SettingsMenu::kKeys        ? "Which key does what: every one can be changed."
                               : chosen == SettingsMenu::kRecommended ? "What works best on this computer."
                               : chosen == SettingsMenu::kReturn      ? "The changes are already saved."
                                                                      : "Back to Windows at once: what you have not saved is lost.";
            const Rectangle foot{panel.x + 46.0f * u, layout.below(), panel.width - 92.0f * u, 32.0f * u};
            writeIn(m_text, say(help), foot, 28.0f * u, kGold);
            writeIn(m_text, say("↑ ↓ choose     ← → change     mouse: click and wheel     Esc back"), Rectangle{foot.x, foot.y + 44.0f * u, foot.width, foot.height}, 26.0f * u, kDim);
        }

        // Which key does what of the pad.
        void drawKeys(float width, float height) const
        {
            const Layout layout = keysLayout(width, height);
            const float u = layout.unit;
            const Rectangle &panel = layout.panel;
            drawPanel(layout, width, height);
            write(m_title, say("Keyboard and mouse"), panel.x + 44.0f * u, panel.y + 22.0f * u, 50.0f * u, kGold);
            for (int i = 0; i < KeysPage::kRows; ++i)
            {
                const Rectangle at = layout.row(i);
                const bool chosen = i == m_page.selected();
                if (i >= KeysPage::kUsual)
                {
                    if (chosen)
                        DrawRectangleRounded(at, 0.25f, 6, kGold);
                    writeIn(m_text, say(i == KeysPage::kUsual ? "Usual keys" : "Back to the settings"), Rectangle{at.x + 18.0f * u, at.y, 480.0f * u, at.height}, 27.0f * u, chosen ? kPaper : kInk);
                    continue;
                }
                const PadActionRow &row = kPadActionRows[static_cast<size_t>(i)];
                if (chosen)
                    DrawRectangleRounded(at, 0.25f, 6, Fade(kGold, 0.25f));
                writeIn(m_text, say(row.label), Rectangle{at.x + 18.0f * u, at.y, 490.0f * u, at.height}, 27.0f * u, kInk);
                for (int which = 0; which < 2; ++which)
                {
                    const Rectangle place = layout.place(i, which);
                    const bool here = chosen && which == m_page.place();
                    const int code = m_keys.of(row.action)[static_cast<size_t>(which)];
                    DrawRectangleRounded(place, 0.3f, 6, here ? kGold : Fade(kInk, 0.07f));
                    writeIn(m_text, here && m_page.isWaiting() ? "..." : nameOf(code), Rectangle{place.x + 8.0f * u, place.y, place.width - 16.0f * u, place.height}, 26.0f * u,
                            here ? kPaper : code == key_code::kNone ? kDim : kInk, 0.5f);
                }
            }
            writeIn(m_text, say(m_page.isWaiting() ? "Press a key, a mouse button or the wheel..." : "↑ ↓ ← → choose     Enter or click: change     Del: remove     Esc: back"),
                    Rectangle{panel.x + 46.0f * u, layout.below(), panel.width - 92.0f * u, 30.0f * u}, 26.0f * u, m_page.isWaiting() ? kGold : kDim);
        }

        // Over the pause menu of the game, what opens this one; and what closes the game, unless its own menu has that.
        void drawHint(float width, float height) const
        {
            const float u = std::min(height / 1080.0f, width / 1240.0f), size = 30.0f * u;
            std::vector<std::string> texts = {say("Tab:  picture, mouse and sound settings")};
            if (!pauseRowsOurs.load(std::memory_order_relaxed))
                texts.push_back(say("F12:  close the game"));
            const float apart = 18.0f * u;
            float wide = -apart;
            for (const std::string &text : texts)
                wide += widthOf(m_title, text, size) + 48.0f * u + apart;
            float left = (width - wide) * 0.5f;
            for (const std::string &text : texts)
            {
                const Rectangle at{left, height - 58.0f * u, widthOf(m_title, text, size) + 48.0f * u, 46.0f * u};
                DrawRectangleRounded(at, 0.5f, 8, Fade(kPaper, 0.85f));
                write(m_title, text, at.x + 24.0f * u, at.y + 8.0f * u, size, kGold);
                left += at.width + apart;
            }
        }

        // What a key has just changed, or something else to tell.
        void drawNote(float width, float height) const
        {
            const float u = std::min(height / 1080.0f, width / 1240.0f), size = 32.0f * u;
            const std::string text = m_told != nullptr ? std::string(say(m_told)) : std::string(say(m_note->label)) + ":  " + say(settingText(*m_note, m_now).c_str());
            const float wide = widthOf(m_text, text, size);
            const Rectangle at{(width - wide) * 0.5f - 24.0f * u, 64.0f * u, wide + 48.0f * u, 50.0f * u};
            DrawRectangleRounded(at, 0.5f, 8, Fade(kPaper, 0.85f));
            write(m_text, text, at.x + 24.0f * u, at.y + 9.0f * u, size, kInk);
        }

        // The window redraws at the monitor's rate whatever the game is doing, so any frame counter on it reads 60. This shows
        // what the game delivers instead: its new pictures per second and its speed in guest vblanks (60 is full speed).
        // The resolution that the renderer works at now, which may be less than the one that was asked for.
        const char *resolution() const
        {
            if (m_renderer != nullptr && m_renderer->drawsNatively())
                return TextFormat("%d x %d", m_nativeSet[0], m_nativeSet[1]);
            for (const SettingRow &row : kSettingRows)
            {
                for (const SettingChoice &choice : row.choices)
                {
                    if (row.field == &Settings::samples && choice.text != nullptr && choice.value == samples())
                        return say(choice.text);
                }
            }
            return "";
        }

        void drawRates() const
        {
            if (m_now.showRates == 0)
                return;
            const std::string text = std::string(TextFormat(say("Real FPS: %.0f    Game speed: %.0f%%    F4: keys    F10: settings"), m_rates.picturesPerSecond,
                                                            m_rates.vblanksPerSecond * 100.0 / refreshRate.load(std::memory_order_relaxed))) + "    " + resolution();
            constexpr float kSize = 26.0f;
            DrawRectangle(8, 8, static_cast<int>(widthOf(m_text, text.c_str(), kSize)) + 24, 38, Fade(BLACK, 0.6f));
            write(m_text, text.c_str(), 20.0f, 13.0f, kSize, RAYWHITE);
        }

        void drawHelp(float width, float height) const
        {
            struct Line
            {
                std::string keys;
                const char *what;
            };
            std::vector<Line> lines{{say("Mouse"), "camera"}};
            for (const PadActionRow &row : kPadActionRows)
            {
                std::string keys;
                for (const int code : m_keys.of(row.action))
                {
                    if (code != key_code::kNone)
                        keys += (keys.empty() ? "" : ", ") + nameOf(code);
                }
                if (!keys.empty())
                    lines.push_back({keys, row.label});
            }
            for (const Line &line : {Line{"F10", "settings"}, Line{"F2", "frame counter"}, Line{"F3", "pictures per second"}, Line{"F5", "next antialiasing"},
                                     Line{"F6", "distance blur"}, Line{"F7", "motion blur"}, Line{"F9", "sound"}, Line{"F11", "full screen or window"}, Line{"F12", "close the game"}, Line{"+  -", "mouse speed"}})
                lines.push_back(line);
            const float u = std::min(height / 1080.0f, width / 1240.0f), size = 25.0f * u, step = 31.0f * u, top = 56.0f * u;
            DrawRectangleRec(Rectangle{8.0f * u, top, 820.0f * u, static_cast<float>(lines.size()) * step + 62.0f * u}, Fade(BLACK, 0.8f));
            write(m_title, say("Keyboard and mouse (F4 hides this)"), 26.0f * u, top + 12.0f * u, size, kGold);
            float y = top + 48.0f * u;
            for (const Line &line : lines)
            {
                writeIn(m_text, line.keys, Rectangle{26.0f * u, y, 340.0f * u, step}, size, RAYWHITE);
                writeIn(m_text, say(line.what), Rectangle{386.0f * u, y, 430.0f * u, step}, size, LIGHTGRAY);
                y += step;
            }
        }

        static constexpr Color kPaper{19, 27, 37, 244}, kInk{226, 230, 233, 255}, kGold{226, 188, 72, 255}, kDim{104, 114, 124, 255};
        static constexpr float kFirstRow = 90.0f; // of a panel, and where the values begin in the rows of the settings
        static constexpr float kValueAt = 560.0f;

        const bool m_unseen = std::getenv("PS2X_HIDDEN_WINDOW") != nullptr; // the window never comes out
        int m_rowsSeen = std::numeric_limits<int>::max();                   // of the window; see rowsOfWindow
        int m_wholeScreen = kBorderless;                                    // the last kind that took the whole screen
        Settings m_now, m_saved; // in use, and in the file
        std::string m_file;
        SettingsMenu m_menu;
        KeyBindings m_keys;
        KeysPage m_page;
        Language m_ofWindows = Language::English, m_language = Language::English;
        AutoSamples m_auto;
        int m_mostOnItsOwn = AutoSamples::kBig, m_most = 0;
        MonitorPace m_monitor;
        ScreenAwake m_awake;
        int m_refreshes = 60; // of the window, a second, and those that there have been
        double m_turnsMeasured = 0.0, m_countedFrom = 0.0;
        int m_turnsCounted = 0;
        int m_samplesSet = 0;  // those that the renderer was asked for last
        std::array<int, 3> m_nativeSet{}; // width, height and samples of the native drawing that it was asked for
        double m_waited = 0.0; // for the graphics card, up to the last measure
        double m_worked = 0.0; // the graphics card
        const SettingRow *m_note = nullptr;
        const char *m_told = nullptr;
        double m_noteUntil = -1.0;
        ps2gs::GpuRenderer *m_renderer = nullptr;
        bool m_help = false, m_shooting = false;
        Motion m_motion;
        GlTimes m_times;
        RenderTexture2D m_ready{};
        uint64_t m_treated = ~0ull, m_flips = 0u;
        std::vector<std::pair<std::string, Image>> m_taken; // shots that are not in their files yet
        double m_takenAt = 0.0;

        // What gets to the window, between two [shown] lines.
        struct Shown
        {
            double told = 0.0, last = 0.0, longest = 0.0, taking = 0.0, drawing = 0.0, swapping = 0.0, age = 0.0;
            uint32_t turns = 0u, pictures = 0u, away = 0u, aged = 0u;
            uint64_t lost = 0u;

            void arrived(double now, uint64_t since)
            {
                ++pictures;
                lost += since - 1u;
                longest = std::max(longest, last != 0.0 ? now - last : 0.0);
                last = now;
            }
        } m_shown;
        uint32_t m_eeSpeed = 2u; // see ps2_host::eeSpeed
        int m_volumeBefore = 100;
        Shader m_shader{};
        int m_gridAt = -1, m_antialiasAt = -1, m_averagedAt = -1, m_gammaAt = -1;
        Font m_title{}, m_text{}, m_bold{};
        bool m_dressed = false; // the buttons that the game draws are keys
        std::optional<ps2gs::TexturePictures> m_keyPictures; // for these keys, in this language
        KeyBindings m_paintedKeys;
        decltype(m_language) m_paintedLanguage{};
        std::chrono::steady_clock::time_point m_sampled = std::chrono::steady_clock::now();
        ps2perf::FrameRates m_rates;
        std::string m_shotPrefix;
        std::vector<Moment> m_shots;
        size_t m_nextShot = 0u;
        std::vector<std::pair<Moment, std::string>> m_script;
        size_t m_nextLine = 0u;
        uint64_t m_vblank = 0u;
        double m_pausedAt = -1.0; // when the game first paused
    };
}

#endif // PS2_HOST_SCREEN_H
