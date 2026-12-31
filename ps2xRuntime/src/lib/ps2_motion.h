#pragma once

#include "raylib.h"
#include "rlgl.h"
#include "runtime/ps2_picture_clock.h"
#include "runtime/ps2_scene_camera.h"
#include <algorithm>
#include <array>
#include <cstdint>

// What moves between the last two pictures of the game, and what can be done with it in the window: a trail along the movement of
// each thing (motion blur), and the pictures that are missing up to the refreshes of the monitor. The graphics card looks for the
// movement itself, by comparing both pictures from a very small size up to an eighth of theirs. It starts from what the cameras of the
// two say (see SceneCamera): all that stands still in the scene can only have moved along one line, and how far depends on its distance.
namespace ps2_host
{
    class Motion
    {
    public:
        bool usable()
        {
            if (!m_tried)
                load();
            return m_works;
        }

        // The target for the next picture, which has to be drawn there upright, as on the screen. When it is not `another` one, but the
        // last again, it takes its place.
        const RenderTexture2D &next(int width, int height, bool another)
        {
            if (m_width != width || m_height != height)
                resize(width, height);
            if (another)
                m_newest ^= 1;
            return m_pictures[static_cast<size_t>(m_newest)];
        }

        // Once the new picture is there, seen from `camera`. `moving` is false when nobody is going to ask how things move.
        void arrived(double now, bool moving, const SceneCamera &camera)
        {
            m_clock.arrived(now);
            m_known = std::min(m_known + 1, 2);
            m_cameras[static_cast<size_t>(m_newest)] = camera;
            const SceneCamera &before = m_cameras[static_cast<size_t>(m_newest ^ 1)];
            m_guided = camera.known && before.known;
            m_moving = moving && m_known == 2 && !(m_guided && isCut(camera, before));
            if (m_moving)
                find();
        }

        const Texture2D &flow() const { return m_flow[0].texture; }

        // Draws the scene over the whole target (`width` x `height`): between the last two pictures when `between`, with trails that
        // last `trail` seconds.
        void draw(double now, float width, float height, bool between, double trail)
        {
            const Texture2D &newest = m_pictures[static_cast<size_t>(m_newest)].texture, &before = m_pictures[static_cast<size_t>(m_newest ^ 1)].texture;
            const float size[2] = {width, height};
            const float phase = m_moving && between ? static_cast<float>(m_clock.phase(now)) : 1.0f;
            const bool going = m_moving && now - m_clock.last() < 0.12; // a scene that has stopped leaves no trails
            const float blur = going ? static_cast<float>(std::min(trail / m_clock.period(), 1.5)) : 0.0f;
            rlDrawRenderBatchActive();
            rlDisableColorBlend();
            BeginShaderMode(m_show);
            SetShaderValue(m_show, m_showAt.size, size, SHADER_UNIFORM_VEC2);
            SetShaderValue(m_show, m_showAt.phase, &phase, SHADER_UNIFORM_FLOAT);
            SetShaderValue(m_show, m_showAt.blur, &blur, SHADER_UNIFORM_FLOAT);
            SetShaderValueTexture(m_show, m_showAt.before, before);
            SetShaderValueTexture(m_show, m_showAt.flow, m_flow[0].texture);
            SetShaderValueTexture(m_show, m_showAt.coarse, m_flow[kLevels - 1].texture);
            DrawTexturePro(newest, Rectangle{0.0f, 0.0f, static_cast<float>(newest.width), static_cast<float>(newest.height)}, Rectangle{0.0f, 0.0f, width, height}, Vector2{}, 0.0f, WHITE);
            EndShaderMode();
            rlEnableColorBlend();
        }

        void forget() { m_known = 0; m_moving = false; }

    private:
        static constexpr int kLevels = 4;
        static constexpr int kWidth = 320, kHeight = 180; // of the first level

        static constexpr const char *kPlain = R"(#version 330
in vec3 vertexPosition; in vec2 vertexTexCoord; in vec4 vertexColor; uniform mat4 mvp;
void main() { gl_Position = mvp * vec4(vertexPosition, 1.0); })";

        // Each level is the average of the points of the one before that it covers.
        static constexpr const char *kSmaller = R"(#version 330
uniform sampler2D texture0; uniform vec2 size; uniform float reach; out vec4 colour;
void main()
{
    vec2 uv = gl_FragCoord.xy / size, step = 1.0 / size / 4.0;
    vec3 sum = vec3(0.0);
    for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) sum += texture(texture0, uv + (vec2(x, y) - 1.5) * step * reach).rgb;
    colour = vec4(sum / 16.0, 1.0);
})";

        // Where each point was in the picture before: the best of standing still on the screen, of what the camera makes of a scene that
        // does not move (what is far away, the ground, and any distance in between) and of what its neighbours of the smaller level found,
        // and then around it. What goes its own way has to look clearly better: branches and tiles have many likenesses.
        static constexpr const char *kFind = R"(#version 330
uniform sampler2D texture0; uniform sampler2D before; uniform sampler2D coarse; uniform vec2 size; uniform int first; uniform int last; out vec4 found;
uniform int guided; uniform vec3 turn[3]; uniform vec3 walk; uniform vec3 down; uniform float height;
vec2 uv, px, best; vec3 far; float least, place = -1.0;
float differ(vec2 f)
{
    float sum = 0.0;
    for (int y = -1; y <= 1; ++y) for (int x = -1; x <= 1; ++x)
    {
        vec2 o = vec2(x, y) * px * 1.5;
        vec3 d = abs(texture(texture0, uv + o).rgb - texture(before, uv + o + f).rgb);
        sum += d.r + d.g + d.b;
    }
    return sum;
}
vec2 at(float nearness) { vec3 p = far + walk * nearness; return p.xy / max(p.z, 1e-3) - uv; }
float nearnessOf(vec2 f) { vec2 q = uv + f, d = walk.xy - q * walk.z; return clamp(dot(q * far.z - far.xy, d) / max(dot(d, d), 1e-12), 0.0, 2.0); }
void tryScene(float nearness)
{
    vec2 f = at(nearness); float c = differ(f) * 0.92 - 0.028;
    if (c < least) { least = c; best = f; place = nearness; }
}
void tryAlone(vec2 f, float extra)
{
    float c = differ(f) + extra; if (guided == 1) c += 0.03 + min(length(f - at(nearnessOf(f))) * 4.0, 0.12);
    if (c < least) { least = c; best = f; place = -1.0; }
}
void main()
{
    uv = gl_FragCoord.xy / size; px = 1.0 / size; best = vec2(0.0); least = differ(best) * 0.92 - 0.03;
    float stride = 0.0; // of nearness, that moves a point one step
    if (guided == 1)
    {
        far = turn[0] * uv.x + turn[1] * uv.y + turn[2]; vec2 d = (walk.xy - (uv + at(0.0)) * walk.z) / max(far.z, 1e-3); stride = min(px.x / max(length(d), 1e-5), 2.0);
        tryScene(0.0);
        float ground = dot(down, vec3(uv, 1.0)); if (ground > 0.0 && height > 0.1) tryScene(ground / height);
    }
    if (first == 1)
    {
        if (guided == 1) for (int i = 1; i <= 16 && float(i) * stride <= 2.0; ++i) tryScene(float(i) * stride);
        for (int y = -5; y <= 5; ++y) for (int x = -6; x <= 6; ++x) tryAlone(vec2(x, y) * px, length(vec2(x, y)) * 0.004);
    }
    else
    {
        // The last level has the most points and the least to find.
        for (int i = 0; i < 9; i += last == 1 ? 2 : 1)
        {
            vec2 f = texture(coarse, uv + vec2(i % 3 - 1, i / 3 - 1) * px * 2.0).xy;
            if (guided == 1) tryScene(nearnessOf(f));
            tryAlone(f, 0.0);
        }
    }
    for (float s = last == 1 ? 0.5 : 1.0; s > 0.2; s *= 0.5)
    {
        if (place >= 0.0 && stride > 0.0) { float middle = place; tryScene(middle + stride * s); tryScene(max(middle - stride * s, 0.0)); }
        vec2 middle = best;
        for (int i = 0; i < 9; ++i) if (i != 4) tryAlone(middle + vec2(i % 3 - 1, i / 3 - 1) * px * s, 0.002);
    }
    found = vec4(best, max(least, 0.0) / 27.0, 1.0);
})";

        // A point agrees with the neighbours of its own colour.
        static constexpr const char *kAgree = R"(#version 330
uniform sampler2D texture0; uniform sampler2D picture; uniform vec2 size; out vec4 found;
void main()
{
    vec2 uv = gl_FragCoord.xy / size, px = 1.0 / size; vec3 mine = texture(picture, uv).rgb; vec3 sum = vec3(0.0); float total = 0.0;
    for (int y = -2; y <= 2; ++y) for (int x = -2; x <= 2; ++x)
    {
        vec2 o = vec2(x, y) * px; vec3 f = texture(texture0, uv + o).xyz, d = texture(picture, uv + o).rgb - mine;
        float w = exp(-dot(d, d) * 60.0 - f.z * 12.0 - dot(vec2(x, y), vec2(x, y)) * 0.15); sum += f * w; total += w;
    }
    found = vec4(sum / max(total, 1e-5), 1.0);
})";

        // Whether it is another scene, from what the smallest level could not explain: once, for all the points.
        static constexpr const char *kShowVertex = R"(#version 330
in vec3 vertexPosition; in vec2 vertexTexCoord; in vec4 vertexColor; uniform mat4 mvp; uniform sampler2D coarse; flat out float cut;
void main()
{
    float sum = 0.0;
    for (int y = 0; y < 5; ++y) for (int x = 0; x < 8; ++x) sum += textureLod(coarse, (vec2(x, y) + 0.5) / vec2(8.0, 5.0), 0.0).z;
    cut = smoothstep(0.075, 0.12, sum / 40.0);
    gl_Position = mvp * vec4(vertexPosition, 1.0);
})";

        static constexpr const char *kShow = R"(#version 330
uniform sampler2D texture0; uniform sampler2D before; uniform sampler2D flow; uniform vec2 size; uniform float phase; uniform float blur;
flat in float cut; out vec4 colour;
float now;
vec3 scene(vec2 p, vec2 v) // at the moment `now` between both pictures, for what moves by v
{
    vec3 last = texture(texture0, p - v * (1.0 - now)).rgb;
    if (now >= 1.0) return last;
    vec3 first = texture(before, p + v * now).rgb;
    float differ = dot(abs(last - first), vec3(0.333));
    // When they do not agree something covers it or lets it be seen: a mix would be a ghost.
    return mix(first, last, mix(now, step(0.5, now), smoothstep(0.06, 0.2, differ)));
}
void main()
{
    vec2 uv = gl_FragCoord.xy / size, px = 1.0 / size;
    vec3 last = texture(texture0, uv).rgb;
    now = cut > 0.5 ? 1.0 : phase;
    vec2 v = texture(flow, uv).xy * (1.0 - cut);
    if (now >= 1.0 && length(v * size) * blur < 1.0) { colour = vec4(last, 1.0); return; }
    // What is the same in both, letters above all, stays where it is however much moves behind.
    float change = 0.0;
    for (int i = 0; i < 5; ++i)
    {
        vec2 o = i == 4 ? vec2(0.0) : vec2(i % 2 * 2 - 1, i / 2 * 2 - 1) * px * 1.5; vec3 d = abs(texture(texture0, uv + o).rgb - texture(before, uv + o).rgb);
        change = max(change, max(d.r, max(d.g, d.b)));
    }
    float still = 1.0 - smoothstep(0.006, 0.018, change); // what is dark is alike without being the same
    vec3 sum; float trail = length(v * size) * blur;
    if (trail < 1.0) sum = scene(uv, v);
    else
    {
        int n = int(clamp(trail * 0.5, 4.0, 14.0)); float jitter = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))), total = 0.0; sum = vec3(0.0);
        for (int i = 0; i < n; ++i)
        {
            vec2 p = uv + v * blur * ((float(i) + jitter) / float(n) - 0.5);
            // What moves otherwise is not part of this trail: who the camera follows stays sharp over the street that goes by.
            float w = 1.02 - smoothstep(0.2, 0.7, length(texture(flow, p).xy - v) / length(v)); sum += scene(p, v) * w; total += w;
        }
        sum /= total;
    }
    colour = vec4(mix(sum, last, still), 1.0);
})";

        struct ShowPlaces { int size, phase, blur, before, flow, coarse; };

        static RenderTexture2D target(int width, int height, int format)
        {
            RenderTexture2D made{};
            made.texture = Texture2D{rlLoadTexture(nullptr, width, height, format, 1), width, height, 1, format};
            made.id = rlLoadFramebuffer();
            if (made.id != 0u && made.texture.id != 0u)
            {
                rlFramebufferAttach(made.id, made.texture.id, RL_ATTACHMENT_COLOR_CHANNEL0, RL_ATTACHMENT_TEXTURE2D, 0);
                if (!rlFramebufferComplete(made.id))
                    made.id = 0u;
                rlDisableFramebuffer();
                SetTextureFilter(made.texture, TEXTURE_FILTER_BILINEAR);
                SetTextureWrap(made.texture, TEXTURE_WRAP_CLAMP);
            }
            return made;
        }

        void load()
        {
            m_tried = true;
            m_smaller = LoadShaderFromMemory(kPlain, kSmaller);
            m_find = LoadShaderFromMemory(kPlain, kFind);
            m_agree = LoadShaderFromMemory(kPlain, kAgree);
            m_show = LoadShaderFromMemory(kShowVertex, kShow);
            for (const Shader &shader : {m_smaller, m_find, m_agree, m_show})
                m_works = m_works && IsShaderValid(shader) && shader.id != rlGetShaderIdDefault();
            m_showAt = {GetShaderLocation(m_show, "size"), GetShaderLocation(m_show, "phase"), GetShaderLocation(m_show, "blur"), GetShaderLocation(m_show, "before"),
                        GetShaderLocation(m_show, "flow"), GetShaderLocation(m_show, "coarse")};
            for (int level = 0; level < kLevels; ++level)
            {
                const size_t i = static_cast<size_t>(level);
                for (auto &side : m_small)
                    side[i] = target(kWidth >> level, kHeight >> level, RL_PIXELFORMAT_UNCOMPRESSED_R16G16B16A16);
                m_flow[i] = target(kWidth >> level, kHeight >> level, RL_PIXELFORMAT_UNCOMPRESSED_R16G16B16A16);
                m_works = m_works && m_flow[i].id != 0u;
            }
            m_loose = target(kWidth, kHeight, RL_PIXELFORMAT_UNCOMPRESSED_R16G16B16A16);
            TraceLog(m_works ? LOG_INFO : LOG_WARNING, "MOTION: %s", m_works ? "the graphics card can follow what moves" : "not available");
        }

        void resize(int width, int height)
        {
            for (RenderTexture2D &picture : m_pictures)
            {
                if (picture.id != 0u)
                    UnloadRenderTexture(picture);
                picture = LoadRenderTexture(width, height);
                SetTextureFilter(picture.texture, TEXTURE_FILTER_BILINEAR);
                SetTextureWrap(picture.texture, TEXTURE_WRAP_CLAMP);
            }
            m_width = width;
            m_height = height;
            forget();
        }

        template <class Set>
        void pass(const Shader &shader, const RenderTexture2D &to, const Texture2D &from, Set &&set)
        {
            BeginTextureMode(to);
            rlDisableColorBlend();
            BeginShaderMode(shader);
            const float size[2] = {static_cast<float>(to.texture.width), static_cast<float>(to.texture.height)};
            SetShaderValue(shader, GetShaderLocation(shader, "size"), size, SHADER_UNIFORM_VEC2);
            set(shader);
            DrawTexturePro(from, Rectangle{0.0f, 0.0f, static_cast<float>(from.width), static_cast<float>(from.height)}, Rectangle{0.0f, 0.0f, size[0], size[1]}, Vector2{}, 0.0f, WHITE);
            EndShaderMode();
            rlEnableColorBlend();
            EndTextureMode();
        }

        // Another place or another shot of a scene: nothing moved from one to the other.
        static bool isCut(const SceneCamera &now, const SceneCamera &before)
        {
            Vector walked{};
            for (size_t i = 0u; i < walked.size(); ++i)
                walked[i] = now.position[i] - before.position[i];
            return dot(now.at, before.at) < 0.8f || dot(walked, walked) > 9.0f;
        }

        // sceneMove for textures, whose second coordinate goes up.
        static Matrix upwards(const Matrix &move)
        {
            Matrix result = move;
            for (size_t i = 0u; i < 3u; ++i)
            {
                result[6u + i] = move[6u + i] + move[3u + i];
                result[3u + i] = -move[3u + i];
            }
            for (size_t column = 0u; column < 3u; ++column)
                result[column * 3u + 1u] = result[column * 3u + 2u] - result[column * 3u + 1u];
            return result;
        }

        void guide(const Shader &shader)
        {
            const int guided = m_guided ? 1 : 0;
            SetShaderValue(shader, GetShaderLocation(shader, "guided"), &guided, SHADER_UNIFORM_INT);
            if (!m_guided)
                return;
            const SceneCamera &now = m_cameras[static_cast<size_t>(m_newest)], &before = m_cameras[static_cast<size_t>(m_newest ^ 1)];
            const Matrix turn = upwards(sceneMove(now, before, false));
            SetShaderValueV(shader, GetShaderLocation(shader, "turn"), turn.data(), SHADER_UNIFORM_VEC3, 3);
            // What walking adds for something one unit away.
            Vector walked{};
            for (size_t i = 0u; i < walked.size(); ++i)
                walked[i] = now.position[i] - before.position[i];
            const float ahead = dot(walked, before.at);
            const float walk[3] = {0.5f * ahead - 0.5f * dot(walked, before.right) / before.window[0], ahead - (0.5f * ahead - 0.5f * dot(walked, before.up) / before.window[1]), ahead};
            const Vector ground = groundward(now);
            const float down[3] = {ground[0], -ground[1], ground[2] + ground[1]}, height = now.position[2] - now.floor;
            SetShaderValue(shader, GetShaderLocation(shader, "walk"), walk, SHADER_UNIFORM_VEC3);
            SetShaderValue(shader, GetShaderLocation(shader, "down"), down, SHADER_UNIFORM_VEC3);
            SetShaderValue(shader, GetShaderLocation(shader, "height"), &height, SHADER_UNIFORM_FLOAT);
        }

        void find()
        {
            const auto shrink = [this](int side)
            {
                for (int level = 0; level < kLevels; ++level)
                {
                    const float reach = level == 0 ? 1.0f : 1.0f;
                    pass(m_smaller, m_small[static_cast<size_t>(side)][static_cast<size_t>(level)],
                         level == 0 ? m_pictures[static_cast<size_t>(side)].texture : m_small[static_cast<size_t>(side)][static_cast<size_t>(level - 1)].texture,
                         [&](const Shader &s) { SetShaderValue(s, GetShaderLocation(s, "reach"), &reach, SHADER_UNIFORM_FLOAT); });
                }
            };
            shrink(m_newest);
            if (m_shrunk != (m_newest ^ 1))
                shrink(m_newest ^ 1);
            m_shrunk = m_newest;
            const auto &now = m_small[static_cast<size_t>(m_newest)], &before = m_small[static_cast<size_t>(m_newest ^ 1)];
            for (int level = kLevels - 1; level >= 0; --level)
            {
                const size_t i = static_cast<size_t>(level);
                const int first = level == kLevels - 1 ? 1 : 0, last = level == 0 ? 1 : 0;
                pass(m_find, level == 0 ? m_loose : m_flow[i], now[i].texture, [&](const Shader &s)
                     {
                         SetShaderValue(s, GetShaderLocation(s, "first"), &first, SHADER_UNIFORM_INT);
                         SetShaderValue(s, GetShaderLocation(s, "last"), &last, SHADER_UNIFORM_INT);
                         guide(s);
                         SetShaderValueTexture(s, GetShaderLocation(s, "before"), before[i].texture);
                         SetShaderValueTexture(s, GetShaderLocation(s, "coarse"), first != 0 ? before[i].texture : m_flow[i + 1u].texture);
                     });
            }
            pass(m_agree, m_flow[0], m_loose.texture, [&](const Shader &s) { SetShaderValueTexture(s, GetShaderLocation(s, "picture"), now[0].texture); });
        }

        bool m_tried = false, m_works = true, m_moving = false, m_guided = false;
        std::array<SceneCamera, 2> m_cameras{};
        int m_width = 0, m_height = 0, m_newest = 0, m_known = 0, m_shrunk = -1;
        Shader m_smaller{}, m_find{}, m_agree{}, m_show{};
        ShowPlaces m_showAt{};
        std::array<RenderTexture2D, 2> m_pictures{};
        std::array<std::array<RenderTexture2D, kLevels>, 2> m_small{};
        std::array<RenderTexture2D, kLevels> m_flow{};
        RenderTexture2D m_loose{};
        PictureClock m_clock;
    };
}
