#include "artwork.h"
#include "disc_image.h"
#include "fixes.h"
#include "game_info.h"
#include "game_process.h"
#include "mounted_disc.h"
#include "texts.h"

#include <windows.h>

#include <commctrl.h>
#include <d2d1.h>
#include <d2d1helper.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{
    using namespace launcher;
    using Microsoft::WRL::ComPtr;
    using Path = std::filesystem::path;

    std::wstring wide(std::string_view text)
    {
        std::wstring result(static_cast<size_t>(MultiByteToWideChar(CP_UTF8, 0u, text.data(), static_cast<int>(text.size()), nullptr, 0)), L'\0');
        MultiByteToWideChar(CP_UTF8, 0u, text.data(), static_cast<int>(text.size()), result.data(), static_cast<int>(result.size()));
        return result;
    }

    std::string narrow(std::wstring_view text)
    {
        std::string result(static_cast<size_t>(WideCharToMultiByte(CP_UTF8, 0u, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr)), '\0');
        WideCharToMultiByte(CP_UTF8, 0u, text.data(), static_cast<int>(text.size()), result.data(), static_cast<int>(result.size()), nullptr, nullptr);
        return result;
    }

    std::string readText(const Path &path)
    {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), {}};
    }

    bool writeText(const Path &path, const std::string &text)
    {
        std::error_code ignored;
        std::filesystem::create_directories(path.parent_path(), ignored);
        std::ofstream out(path, std::ios::binary);
        out << text;
        out.close();
        return out.good();
    }

    std::wstring filled(std::wstring text, const std::vector<std::wstring> &values)
    {
        size_t at = 0u;
        for (const std::wstring &value : values)
        {
            at = text.find(L"%s", at);
            if (at == std::wstring::npos)
                break;
            text.replace(at, 2u, value);
            at += value.size();
        }
        return text;
    }

    // What belongs to whoever plays is next to the launcher, so that all of a game is in one folder that can be moved or copied. Where
    // Windows does not let it write there, as in Program Files, it goes to the saved games of the user.
    Path playerFolder(const Path &home, const std::wstring &title)
    {
        std::error_code ignored;
        const Path own = home / "player", trial = own / "trial.txt";
        if (writeText(trial, {}))
        {
            std::filesystem::remove(trial, ignored);
            return own;
        }
        PWSTR folder = nullptr;
        if (FAILED(SHGetKnownFolderPath(FOLDERID_SavedGames, KF_FLAG_CREATE, nullptr, &folder)))
            return {};
        const Path other = Path(folder) / title;
        CoTaskMemFree(folder);
        return other;
    }

    enum class Stage
    {
        empty, // no image has been chosen
        checking,
        wrong, // the image that was chosen does not do
        ready,
        preparing,
        copying,
        starting,
        playing, // the window is hidden
        failed,
        ended
    };

    // What the window shows.
    struct Scene
    {
        Stage stage = Stage::empty;
        const wchar_t *Texts::*title = &Texts::chooseTitle;
        const wchar_t *Texts::*body = &Texts::chooseBody; // without one, `said` as it is
        std::vector<std::wstring> said;
        double part = -1.0; // of the work, when it is known
    };

    enum Font
    {
        kTitle,
        kHeading,
        kBody,
        kFile,
        kButton,
        kSmall,
        kFonts
    };

    enum Control
    {
        kPrimary = 100,
        kSecondary,
        kSaves,
        kLanguage
    };

    constexpr UINT kNews = WM_APP + 1, kWake = WM_APP + 2;
    constexpr float kWidth = 780.0f, kHeight = 470.0f, kDiscX = 622.0f, kDiscY = 214.0f, kDiscRadius = 206.0f, kDiscSide = 492.0f;
    constexpr uint32_t kInk = 0xF3F1EC, kSoft = 0xA3ABB6, kDim = 0x767F8B, kAccent = 0xF7BC45, kGood = 0x74D093, kBad = 0xFF8E72;
    constexpr wchar_t kClass[] = L"PS2XLauncher";

    D2D1_COLOR_F colour(uint32_t rgb, float alpha = 1.0f) { return D2D1::ColorF(rgb, alpha); }

    class Launcher
    {
    public:
        // `home`: the folder of the launcher. `player`: the one with what belongs to whoever plays.
        Launcher(GameInfo game, std::vector<FixedFile> fixes, std::string version, Path home, Path player, bool quiet)
            : m_game(std::move(game)), m_fixes(std::move(fixes)), m_version(std::move(version)), m_home(std::move(home)), m_player(std::move(player)), m_quiet(quiet)
        {
            const std::string config = readText(m_player / "launcher.txt");
            const auto place = [&](const char *key, const char *usual)
            { const std::string other = settingOf(config, key); return other.empty() ? m_player / usual : Path(wide(other)); };
            m_settings = place("settings", "settings.txt");
            m_saves = place("saves", "saves");
            m_image = wide(settingOf(config, "iso"));
            const std::string language = settingOf(readText(m_settings), "language");
            const bool spanish = language == "2" || ((language.empty() || language == "0") && PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_SPANISH);
            m_texts = spanish ? &kSpanish : &kEnglish;
        }

        bool open(const std::wstring &title)
        {
            m_title = title;
            if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, m_d2d.GetAddressOf())) ||
                FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown **>(m_dwrite.GetAddressOf()))))
                return false;
            constexpr struct { float size; DWRITE_FONT_WEIGHT weight; } kFontsOf[kFonts] = {{58.0f, DWRITE_FONT_WEIGHT_BOLD}, {17.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD}, {14.0f, DWRITE_FONT_WEIGHT_NORMAL}, {13.0f, DWRITE_FONT_WEIGHT_NORMAL}, {16.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD}, {12.5f, DWRITE_FONT_WEIGHT_NORMAL}};
            for (int i = 0; i < kFonts; ++i)
            {
                if (FAILED(m_dwrite->CreateTextFormat(L"Segoe UI", nullptr, kFontsOf[i].weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, kFontsOf[i].size, L"", m_fonts[i].GetAddressOf())))
                    return false;
            }
            // Of a path that does not fit, its end is what says most.
            const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, L'\\', 2u};
            ComPtr<IDWriteInlineObject> dots;
            m_dwrite->CreateEllipsisTrimmingSign(m_fonts[kFile].Get(), dots.GetAddressOf());
            m_fonts[kFile]->SetTrimming(&trimming, dots.Get());
            m_fonts[kFile]->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

            WNDCLASSEXW kind{sizeof(kind)};
            kind.lpfnWndProc = [](HWND window, UINT message, WPARAM w, LPARAM l) -> LRESULT
            {
                if (message == WM_NCCREATE)
                    SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW *>(l)->lpCreateParams));
                auto *const self = reinterpret_cast<Launcher *>(GetWindowLongPtrW(window, GWLP_USERDATA));
                return self != nullptr ? self->handle(window, message, w, l) : DefWindowProcW(window, message, w, l);
            };
            kind.hInstance = GetModuleHandleW(nullptr);
            kind.hIcon = LoadIconW(kind.hInstance, MAKEINTRESOURCEW(1));
            kind.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            kind.lpszClassName = kClass;
            RegisterClassExW(&kind);
            m_window = CreateWindowExW(WS_EX_ACCEPTFILES, kClass, title.c_str(), kStyle, CW_USEDEFAULT, CW_USEDEFAULT, 400, 300, nullptr, nullptr, kind.hInstance, this);
            if (m_window == nullptr)
                return false;
            const BOOL dark = TRUE;
            const COLORREF caption = RGB(0x17, 0x1B, 0x22);
            DwmSetWindowAttribute(m_window, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
            DwmSetWindowAttribute(m_window, 35 /* DWMWA_CAPTION_COLOR */, &caption, sizeof(caption));

            for (Button &button : m_buttons)
            {
                button.window = CreateWindowExW(0u, L"BUTTON", L"", WS_CHILD | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 0, 0, m_window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(button.id)), kind.hInstance, nullptr);
                SetWindowSubclass(button.window, [](HWND window, UINT message, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR data) -> LRESULT
                                  {
                                      HWND &under = reinterpret_cast<Launcher *>(data)->m_under;
                                      if (message == WM_MOUSEMOVE && under != window)
                                      {
                                          TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window, 0u};
                                          TrackMouseEvent(&track);
                                          under = window;
                                          InvalidateRect(window, nullptr, FALSE);
                                      }
                                      if (message == WM_MOUSELEAVE)
                                      {
                                          under = nullptr;
                                          InvalidateRect(window, nullptr, FALSE);
                                      }
                                      if (message == WM_SETCURSOR)
                                          return SetCursor(LoadCursorW(nullptr, IDC_HAND)), TRUE;
                                      return DefSubclassProc(window, message, w, l); }, 1u, reinterpret_cast<DWORD_PTR>(this));
            }

            // In the middle of the screen where the pointer is.
            POINT pointer{};
            GetCursorPos(&pointer);
            MONITORINFO monitor{sizeof(monitor)};
            GetMonitorInfoW(MonitorFromPoint(pointer, MONITOR_DEFAULTTOPRIMARY), &monitor);
            SetWindowPos(m_window, nullptr, monitor.rcWork.left, monitor.rcWork.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            m_scale = static_cast<float>(GetDpiForWindow(m_window)) / 96.0f;
            const SIZE size = outerSize();
            SetWindowPos(m_window, nullptr, (monitor.rcWork.left + monitor.rcWork.right - size.cx) / 2, (monitor.rcWork.top + monitor.rcWork.bottom - size.cy) / 2, size.cx, size.cy, SWP_NOZORDER | SWP_NOACTIVATE);
            arrange();

            m_play = m_quiet;
            if (m_image.empty())
                show({});
            else
                choose(m_image);
            return true;
        }

        // Another one than the last time, from the command line or dropped on the window.
        void setImage(const Path &image) { m_image = image; }

        void finish()
        {
            m_leave = true;
            if (m_worker.joinable())
                m_worker.join();
        }

    private:
        static constexpr DWORD kStyle = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;

        struct Button
        {
            int id = 0;
            D2D1_RECT_F place{};
            HWND window = nullptr;
        };

        // ---- What it does

        bool busy() const { return m_scene.stage == Stage::checking || (m_scene.stage >= Stage::preparing && m_scene.stage <= Stage::playing); }

        void say(Scene scene) const { PostMessageW(m_window, kNews, 0u, reinterpret_cast<LPARAM>(new Scene(std::move(scene)))); }
        void fail(const wchar_t *Texts::*why, std::vector<std::wstring> said = {}) const { say({Stage::failed, &Texts::failed, why, std::move(said)}); }

        void work(std::function<void()> what)
        {
            if (m_worker.joinable())
                m_worker.join();
            m_worker = std::thread(std::move(what));
        }

        void choose(const Path &image)
        {
            m_image = image;
            show({Stage::checking, &Texts::checking, nullptr, {image.wstring()}});
            work([this, image]
                 {
                     const Check check = checkImage(image, m_game, m_fixes);
                     wchar_t size[64]{};
                     StrFormatByteSizeW(static_cast<LONGLONG>(check.missingBytes), size, 64u);
                     const std::wstring detail = wide(check.detail);
                     switch (check.verdict)
                     {
                     case Verdict::good: return say({Stage::ready, &Texts::ready, nullptr, {image.wstring()}});
                     case Verdict::missing: return say({Stage::wrong, &Texts::wrong, &Texts::missing});
                     case Verdict::notDisc: return say({Stage::wrong, &Texts::wrong, &Texts::notDisc});
                     case Verdict::compressed: return say({Stage::wrong, &Texts::wrong, &Texts::compressed, {detail}});
                     case Verdict::cutShort: return say({Stage::wrong, &Texts::wrong, &Texts::cutShort, {size}});
                     case Verdict::otherGame: return say({Stage::wrong, &Texts::wrong, &Texts::otherGame, {detail.empty() ? L"?" : detail}});
                     case Verdict::changed: return say({Stage::wrong, &Texts::wrong, &Texts::changed});
                     } });
        }

        void askForImage()
        {
            ComPtr<IFileOpenDialog> dialog;
            if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.GetAddressOf()))))
                return;
            const COMDLG_FILTERSPEC kinds[] = {{m_texts->images, L"*.iso"}, {m_texts->allFiles, L"*.*"}};
            dialog->SetFileTypes(2u, kinds);
            dialog->SetTitle(m_texts->choose);
            ComPtr<IShellItem> item;
            PWSTR path = nullptr;
            if (SUCCEEDED(dialog->Show(m_window)) && SUCCEEDED(dialog->GetResult(item.GetAddressOf())) && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
            {
                choose(path);
                CoTaskMemFree(path);
            }
        }

        void play()
        {
            show({Stage::starting, &Texts::starting, &Texts::startingBody});
            work([this, image = m_image] { run(image); });
        }

        // From the image to the end of the game, in a thread of its own.
        void run(const Path &image)
        {
            const HMODULE vulkan = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (vulkan == nullptr)
                return fail(&Texts::noVulkan);
            FreeLibrary(vulkan);
            if (!IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE))
                return fail(&Texts::oldProcessor);
            const Path executable = (m_home / m_game.run).make_preferred();
            std::error_code error;
            if (!std::filesystem::exists(executable, error))
                return fail(&Texts::noProgram, {wide(m_game.run)});

            const auto progressOf = [this](Stage stage, const wchar_t *Texts::*title, const wchar_t *Texts::*body)
            { return [=, this, last = -1](double part) mutable { if (std::exchange(last, static_cast<int>(part * 200.0)) != static_cast<int>(part * 200.0)) say({stage, title, body, {}, part}); return !m_leave.load(); }; };
            DiscImage disc(image);
            std::filesystem::create_directories(m_player, error);
            if (!prepareFixes(disc, m_fixes, m_version, m_player, progressOf(Stage::preparing, &Texts::preparing, &Texts::preparingBody)))
                return m_leave ? say({Stage::ended}) : fail(&Texts::cannotWrite, {m_player.wstring()});

            MountedDisc mounted;
            Path root = mounted.mount(image);
            if (root.empty())
                root = driveWith(m_game);
            if (root.empty())
            {
                root = forTheGame(m_player) / "disc";
                if (!copyDisc(disc, root, progressOf(Stage::copying, &Texts::copying, &Texts::copyingBody)))
                {
                    if (m_leave)
                        return say({Stage::ended});
                    return std::filesystem::space(m_player, error).available < 64u * 1024u * 1024u ? fail(&Texts::noRoom) : fail(&Texts::cannotWrite, {m_player.wstring()});
                }
            }
            say({Stage::starting, &Texts::starting, &Texts::startingBody});

            std::filesystem::create_directories(m_saves, error);
            const Path player = forTheGame(m_player), logs = logFolder(player / "logs");
            Variables variables;
            for (const auto &[name, value] : m_game.variables)
                variables[wide(name)] = wide(value);
            variables[L"PS2X_SETTINGS"] = (forTheGame(m_settings.parent_path()) / m_settings.filename()).wstring();
            variables[L"PS2X_MEMORY_CARDS"] = forTheGame(m_saves).wstring();
            variables[L"PS2X_SHADER_CACHE"] = (player / "shaders.bin").wstring();
            variables[L"PS2X_DISC_FIXES"] = (player / "fixes").wstring();
            variables[L"PS2X_LANGUAGES"] = (player / "languages").wstring();
            GameProcess game;
            if (!game.start(executable, root / m_game.program, logs, variables, mounted.handle()))
                return fail(&Texts::noProgram, {wide(m_game.run)});
            m_log = logs / "stderr.log";

            DWORD code = 0u;
            bool ended = false;
            HWND window = nullptr;
            for (int tries = 0; tries < 900 && window == nullptr && !ended; ++tries)
            {
                ended = game.ended(100u, code);
                window = game.window();
            }
            if (!ended)
            {
                m_gameWindow = window;
                SetForegroundWindow(window);
                say({Stage::playing});
                game.ended(INFINITE, code);
                m_gameWindow = nullptr;
            }
            if (code == 0u)
                return say({Stage::ended});
            say({Stage::failed, &Texts::closed, &Texts::crashed, {std::format(L"{:X}", code)}});
        }

        // A new one for this time. The last five are kept.
        static Path logFolder(const Path &logs)
        {
            std::error_code error;
            std::vector<Path> old;
            for (const auto &entry : std::filesystem::directory_iterator(logs, error))
            {
                if (entry.is_directory(error) && PathMatchSpecW(entry.path().filename().c_str(), L"????-??-?? ??.??.??"))
                    old.push_back(entry.path());
            }
            std::ranges::sort(old);
            for (size_t i = 0u; i + 4u < old.size(); ++i)
                std::filesystem::remove_all(old[i], error);
            SYSTEMTIME now{};
            GetLocalTime(&now);
            const Path folder = logs / std::format(L"{:04}-{:02}-{:02} {:02}.{:02}.{:02}", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
            std::filesystem::create_directories(folder, error);
            return folder;
        }

        void setSetting(const Path &file, const char *key, const std::string &value) const { writeText(file, withSetting(readText(file), key, value)); }

        void press(int id)
        {
            const Stage stage = m_scene.stage;
            if (id == kPrimary && !busy())
                stage == Stage::ready || stage == Stage::failed ? play() : askForImage();
            else if (id == kSecondary && stage == Stage::failed)
                ShellExecuteW(m_window, L"open", m_log.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            else if (id == kSecondary && stage == Stage::ready)
                askForImage();
            else if (id == kSaves)
            {
                std::error_code ignored;
                std::filesystem::create_directories(m_saves, ignored);
                ShellExecuteW(m_window, L"open", m_saves.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            else if (id == kLanguage)
            {
                m_texts = m_texts == &kSpanish ? &kEnglish : &kSpanish;
                setSetting(m_settings, "language", m_texts == &kSpanish ? "2" : "1"); // for the game too
                show(m_scene);
            }
        }

        // ---- What it shows

        // The same game has another program in each part of the world, so the one that is needed is said in full.
        std::wstring gameName() const
        {
            const std::string &region = m_game.region;
            const std::wstring where = region == "US" ? m_texts->unitedStates : region == "EU" ? m_texts->europe : region == "JP" ? m_texts->japan : wide(region);
            return wide(m_game.title) + L" (" + where + (where.empty() ? L"" : L", ") + wide(serialOf(m_game.program)) + L")";
        }

        std::wstring bodyText() const
        {
            if (m_scene.body == nullptr)
                return m_scene.said.empty() ? std::wstring() : m_scene.said[0];
            std::wstring text = m_texts->*m_scene.body;
            if (const size_t at = text.find(L"%g"); at != std::wstring::npos)
                text.replace(at, 2u, gameName());
            return filled(std::move(text), m_scene.said);
        }

        void show(Scene scene)
        {
            m_scene = std::move(scene);
            const Stage stage = m_scene.stage;
            if (stage == Stage::ended || (m_closing && stage == Stage::failed))
            {
                DestroyWindow(m_window);
                return;
            }
            if (stage == Stage::ready)
            {
                setSetting(m_player / "launcher.txt", "iso", narrow(m_image.wstring()));
                if (std::exchange(m_play, false))
                    return play();
            }
            const bool unseen = stage == Stage::playing || m_closing;
            if (unseen)
                ShowWindow(m_window, SW_HIDE);

            const wchar_t *const primary = stage == Stage::empty ? m_texts->choose : stage == Stage::wrong ? m_texts->chooseOther : m_texts->play;
            const wchar_t *const secondary = stage == Stage::failed ? (m_log.empty() ? L"" : m_texts->openLog) : stage == Stage::ready ? m_texts->change : L"";
            const std::array<const wchar_t *, 4> names = {primary, secondary, m_texts->saves, m_texts->otherLanguage};
            for (size_t i = 0u; i < m_buttons.size(); ++i)
            {
                SetWindowTextW(m_buttons[i].window, names[i]);
                ShowWindow(m_buttons[i].window, names[i][0] != 0 ? SW_SHOWNA : SW_HIDE);
                EnableWindow(m_buttons[i].window, i >= 2u || !busy());
            }
            // Whoever does not see the window hears how it goes from its title.
            SetWindowTextW(m_window, (m_title + L" – " + m_texts->*m_scene.title + (stage == Stage::wrong || stage == Stage::failed ? L". " + bodyText() : L"")).c_str());
            if (GetFocus() == nullptr || !IsWindowEnabled(GetFocus()) || GetFocus() == m_window)
                SetFocus(m_buttons[0].window);
            if (busy() && m_scene.part < 0.0 && !unseen)
                SetTimer(m_window, 1u, 30u, nullptr);
            else
                KillTimer(m_window, 1u);
            RedrawWindow(m_window, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
            // The first time, after a game that did not end well, and when what was going to go by itself needs somebody.
            const bool quiet = m_quiet && (stage == Stage::checking || stage == Stage::starting);
            if (!unseen && !quiet && !IsWindowVisible(m_window))
            {
                m_quiet = m_play = false;
                ShowWindow(m_window, SW_SHOWNORMAL);
                SetForegroundWindow(m_window);
            }
        }

        SIZE outerSize() const
        {
            RECT area{0, 0, std::lround(kWidth * m_scale), std::lround(kHeight * m_scale)};
            AdjustWindowRectExForDpi(&area, kStyle, FALSE, 0u, static_cast<UINT>(m_scale * 96.0f + 0.5f));
            return {area.right - area.left, area.bottom - area.top};
        }

        void arrange()
        {
            for (const Button &button : m_buttons)
                SetWindowPos(button.window, nullptr, std::lround(button.place.left * m_scale), std::lround(button.place.top * m_scale), std::lround((button.place.right - button.place.left) * m_scale), std::lround((button.place.bottom - button.place.top) * m_scale), SWP_NOZORDER | SWP_NOACTIVATE);
        }

        // Draws in memory and then all at once. The corner of `target` is at (left, top) of the window.
        void paint(HDC target, const RECT &area, float left, float top, const std::function<void()> &what)
        {
            if (m_target == nullptr)
            {
                const float dpi = m_scale * 96.0f;
                const auto properties = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), dpi, dpi);
                if (FAILED(m_d2d->CreateDCRenderTarget(&properties, m_target.ReleaseAndGetAddressOf())))
                    return;
                const int side = static_cast<int>(kDiscSide * m_scale);
                const std::vector<uint32_t> picture = drawDisc(side, kDiscRadius * m_scale);
                m_target->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(side), static_cast<UINT32>(side)), picture.data(), static_cast<UINT32>(side) * 4u, D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi), m_disc.ReleaseAndGetAddressOf());
            }
            const HDC memory = CreateCompatibleDC(target);
            const HBITMAP bitmap = CreateCompatibleBitmap(target, area.right, area.bottom);
            const HGDIOBJ before = SelectObject(memory, bitmap);
            if (SUCCEEDED(m_target->BindDC(memory, &area)))
            {
                m_target->BeginDraw();
                m_target->SetTransform(D2D1::Matrix3x2F::Translation(-left, -top));
                paintScene();
                if (what)
                    what();
                if (m_target->EndDraw() == static_cast<HRESULT>(D2DERR_RECREATE_TARGET))
                {
                    m_target.Reset();
                    InvalidateRect(m_window, nullptr, FALSE);
                }
            }
            BitBlt(target, 0, 0, area.right, area.bottom, memory, 0, 0, SRCCOPY);
            SelectObject(memory, before);
            DeleteObject(bitmap);
            DeleteDC(memory);
        }

        ComPtr<ID2D1SolidColorBrush> brush(uint32_t rgb, float alpha = 1.0f) const
        {
            ComPtr<ID2D1SolidColorBrush> result;
            m_target->CreateSolidColorBrush(colour(rgb, alpha), result.GetAddressOf());
            return result;
        }

        ComPtr<ID2D1LinearGradientBrush> gradient(D2D1_POINT_2F from, D2D1_POINT_2F to, std::initializer_list<D2D1_GRADIENT_STOP> stops) const
        {
            ComPtr<ID2D1GradientStopCollection> list;
            ComPtr<ID2D1LinearGradientBrush> result;
            m_target->CreateGradientStopCollection(stops.begin(), static_cast<UINT32>(stops.size()), list.GetAddressOf());
            m_target->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(from, to), list.Get(), result.GetAddressOf());
            return result;
        }

        void write(const std::wstring &text, Font font, D2D1_RECT_F box, uint32_t rgb, DWRITE_TEXT_ALIGNMENT across = DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT down = DWRITE_PARAGRAPH_ALIGNMENT_NEAR) const
        {
            m_fonts[font]->SetTextAlignment(across);
            m_fonts[font]->SetParagraphAlignment(down);
            m_target->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()), m_fonts[font].Get(), box, brush(rgb).Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        // Everything but the buttons.
        void paintScene() const
        {
            m_target->Clear(colour(0x0C0E12));
            const auto back = gradient({0.0f, 0.0f}, {0.0f, kHeight}, {{0.0f, colour(0x171B22)}, {1.0f, colour(0x0C0E12)}});
            m_target->FillRectangle(D2D1::RectF(0.0f, 0.0f, kWidth, kHeight), back.Get());
            if (m_disc != nullptr)
                m_target->DrawBitmap(m_disc.Get(), D2D1::RectF(kDiscX - kDiscSide / 2.0f, kDiscY - kDiscSide / 2.0f, kDiscX + kDiscSide / 2.0f, kDiscY + kDiscSide / 2.0f));

            write(wide(m_game.title), kTitle, D2D1::RectF(38.0f, 16.0f, 440.0f, 96.0f), kInk);
            write(m_texts->subtitle, kBody, D2D1::RectF(42.0f, 96.0f, 440.0f, 120.0f), kSoft);

            const D2D1_ROUNDED_RECT card = D2D1::RoundedRect(D2D1::RectF(40.0f, 136.0f, 452.0f, 296.0f), 12.0f, 12.0f);
            m_target->FillRoundedRectangle(card, brush(0x1A1F27, 0.94f).Get());
            ComPtr<ID2D1StrokeStyle> dashes;
            if (m_scene.stage == Stage::empty) // where the file can be dropped
                m_d2d->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND, 10.0f, D2D1_DASH_STYLE_DASH), nullptr, 0u, dashes.GetAddressOf());
            m_target->DrawRoundedRectangle(card, brush(dashes != nullptr ? 0x4A5361 : 0x2C343F).Get(), 1.2f, dashes.Get());
            paintSign();
            write(m_texts->*m_scene.title, kHeading, D2D1::RectF(100.0f, 154.0f, 436.0f, 180.0f), kInk);
            const bool file = m_scene.body == nullptr;
            write(bodyText(), file ? kFile : kBody, D2D1::RectF(100.0f, 183.0f, 434.0f, file ? 203.0f : 250.0f), kSoft);
            if (m_scene.stage == Stage::ready)
                write(m_texts->readyHint, kSmall, D2D1::RectF(100.0f, 226.0f, 434.0f, 280.0f), kDim);
            if (busy())
            {
                const D2D1_RECT_F bar = D2D1::RectF(100.0f, 262.0f, 432.0f, 267.0f);
                m_target->FillRoundedRectangle(D2D1::RoundedRect(bar, 2.5f, 2.5f), brush(0x2C343F).Get());
                float first = 0.0f, last = static_cast<float>(m_scene.part);
                if (m_scene.part < 0.0) // nobody knows how much is left: it goes from one end to the other
                {
                    const float at = static_cast<float>(GetTickCount64() % 1400u) / 1400.0f * 1.35f;
                    first = std::clamp(at - 0.35f, 0.0f, 1.0f);
                    last = std::clamp(at, 0.0f, 1.0f);
                }
                const float width = bar.right - bar.left;
                if (last > first)
                    m_target->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bar.left + first * width, bar.top, bar.left + last * width, bar.bottom), 2.5f, 2.5f), brush(kAccent).Get());
            }
            write(m_texts->notice, kSmall, D2D1::RectF(40.0f, 434.0f, 600.0f, 456.0f), kDim);
        }

        // Next to the title: how it goes, at a glance.
        void paintSign() const
        {
            const D2D1_POINT_2F centre{74.0f, 167.0f};
            const D2D1_ELLIPSE circle = D2D1::Ellipse(centre, 12.0f, 12.0f);
            const auto line = [&](float x1, float y1, float x2, float y2, uint32_t rgb)
            {
                ComPtr<ID2D1StrokeStyle> round;
                m_d2d->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND), nullptr, 0u, round.GetAddressOf());
                m_target->DrawLine({centre.x + x1, centre.y + y1}, {centre.x + x2, centre.y + y2}, brush(rgb).Get(), 2.4f, round.Get());
            };
            if (m_scene.stage == Stage::ready)
            {
                m_target->FillEllipse(circle, brush(kGood).Get());
                line(-5.0f, 0.5f, -1.5f, 4.0f, 0x10241A);
                line(-1.5f, 4.0f, 5.2f, -3.8f, 0x10241A);
            }
            else if (m_scene.stage == Stage::wrong || m_scene.stage == Stage::failed)
            {
                m_target->FillEllipse(circle, brush(kBad).Get());
                line(0.0f, -5.6f, 0.0f, 1.0f, 0x2B120B);
                line(0.0f, 5.4f, 0.0f, 5.5f, 0x2B120B);
            }
            else // a disc
            {
                m_target->DrawEllipse(D2D1::Ellipse(centre, 11.0f, 11.0f), brush(kAccent).Get(), 2.2f);
                m_target->FillEllipse(D2D1::Ellipse(centre, 3.2f, 3.2f), brush(kAccent).Get());
            }
        }

        void paintButton(const Button &button, UINT state) const
        {
            wchar_t name[128]{};
            GetWindowTextW(button.window, name, 128);
            const bool off = (state & ODS_DISABLED) != 0u, pressed = (state & ODS_SELECTED) != 0u, under = m_under == button.window && !off;
            const D2D1_RECT_F &place = button.place;
            const D2D1_ROUNDED_RECT shape = D2D1::RoundedRect(D2D1::RectF(place.left + 2.5f, place.top + 2.5f, place.right - 2.5f, place.bottom - 2.5f), 9.0f, 9.0f);
            if (button.id == kPrimary)
            {
                m_target->FillRoundedRectangle(shape, brush(off ? 0x2A313B : pressed ? 0xDDA235 : under ? 0xFFCB62 : kAccent).Get());
                write(name, kButton, place, off ? kDim : 0x201705, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            }
            else if (button.id == kSecondary)
            {
                m_target->FillRoundedRectangle(shape, brush(pressed ? 0x10141A : under ? 0x2A313B : 0x1A1F27).Get());
                m_target->DrawRoundedRectangle(shape, brush(0x434C59).Get(), 1.2f);
                write(name, kBody, place, kInk, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            }
            else
                write(name, kBody, D2D1::RectF(place.left + 8.0f, place.top, place.right, place.bottom), under ? kAccent : kSoft, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            if ((state & ODS_FOCUS) != 0u && (state & ODS_NOFOCUSRECT) == 0u)
                m_target->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(place.left + 1.0f, place.top + 1.0f, place.right - 1.0f, place.bottom - 1.0f), 10.5f, 10.5f), brush(kInk).Get(), 1.6f);
        }

        LRESULT handle(HWND window, UINT message, WPARAM w, LPARAM l)
        {
            switch (message)
            {
            case kNews:
            {
                const std::unique_ptr<Scene> scene(reinterpret_cast<Scene *>(l));
                show(std::move(*scene));
                return 0;
            }
            case kWake: // it was opened a second time
                if (m_scene.stage == Stage::playing)
                    SetForegroundWindow(m_gameWindow);
                else
                {
                    ShowWindow(window, SW_SHOWNORMAL);
                    SetForegroundWindow(window);
                }
                return 0;
            case WM_COMMAND:
                if (LOWORD(w) == IDCANCEL)
                    SendMessageW(window, WM_CLOSE, 0u, 0);
                else if (LOWORD(w) == IDOK)
                    press(GetParent(GetFocus()) == window ? GetDlgCtrlID(GetFocus()) : static_cast<int>(kPrimary));
                else if (HIWORD(w) == BN_CLICKED)
                    press(LOWORD(w));
                return 0;
            case WM_DROPFILES:
            {
                const HDROP drop = reinterpret_cast<HDROP>(w);
                std::wstring path(DragQueryFileW(drop, 0u, nullptr, 0u), L'\0');
                DragQueryFileW(drop, 0u, path.data(), static_cast<UINT>(path.size() + 1u));
                DragFinish(drop);
                if (!busy())
                    choose(path);
                return 0;
            }
            case WM_DRAWITEM:
            {
                const auto &item = *reinterpret_cast<const DRAWITEMSTRUCT *>(l);
                const auto button = std::ranges::find(m_buttons, static_cast<int>(item.CtlID), &Button::id);
                if (button != m_buttons.end())
                    paint(item.hDC, item.rcItem, button->place.left, button->place.top, [&] { paintButton(*button, item.itemState); });
                return TRUE;
            }
            case WM_PAINT:
            {
                PAINTSTRUCT area;
                const HDC target = BeginPaint(window, &area);
                RECT whole;
                GetClientRect(window, &whole);
                paint(target, whole, 0.0f, 0.0f, {});
                EndPaint(window, &area);
                return 0;
            }
            case WM_ERASEBKGND:
                return 1;
            case WM_TIMER:
            {
                const RECT bar{std::lround(96.0f * m_scale), std::lround(258.0f * m_scale), std::lround(436.0f * m_scale), std::lround(271.0f * m_scale)};
                InvalidateRect(window, &bar, FALSE);
                return 0;
            }
            case WM_DPICHANGED:
            {
                m_scale = static_cast<float>(LOWORD(w)) / 96.0f;
                m_target.Reset();
                const SIZE size = outerSize();
                const RECT &wanted = *reinterpret_cast<const RECT *>(l);
                SetWindowPos(window, nullptr, wanted.left, wanted.top, size.cx, size.cy, SWP_NOZORDER | SWP_NOACTIVATE);
                arrange();
                RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
                return 0;
            }
            case WM_CLOSE:
                if (!busy())
                    return DestroyWindow(window), 0;
                m_leave = m_closing = true; // the game that is opening goes on, and then this ends with it
                ShowWindow(window, SW_HIDE);
                return 0;
            case WM_DESTROY:
                PostQuitMessage(0);
                return 0;
            default:
                return DefWindowProcW(window, message, w, l);
            }
        }

        GameInfo m_game;
        std::vector<FixedFile> m_fixes;
        std::string m_version;
        Path m_home, m_player, m_settings, m_saves, m_image, m_log;
        const Texts *m_texts = &kEnglish;
        std::wstring m_title;

        HWND m_window = nullptr, m_under = nullptr;
        std::array<Button, 4> m_buttons = {{{kPrimary, {40.0f, 312.0f, 236.0f, 366.0f}}, {kSecondary, {246.0f, 312.0f, 416.0f, 366.0f}}, {kSaves, {32.0f, 384.0f, 224.0f, 416.0f}}, {kLanguage, {224.0f, 384.0f, 304.0f, 416.0f}}}};
        float m_scale = 1.0f;
        ComPtr<ID2D1Factory> m_d2d;
        ComPtr<IDWriteFactory> m_dwrite;
        mutable ComPtr<IDWriteTextFormat> m_fonts[kFonts];
        ComPtr<ID2D1DCRenderTarget> m_target;
        ComPtr<ID2D1Bitmap> m_disc;

        Scene m_scene;
        bool m_quiet = false, m_play = false, m_closing = false; // without a window while all goes well; to play as soon as it can; to end with the game
        std::atomic<HWND> m_gameWindow = nullptr;
        std::atomic<bool> m_leave = false;
        std::thread m_worker;
    };
}

// Launcher.exe [the image] [--play] [--player <folder>]
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    SetErrorMode(SEM_FAILCRITICALERRORS); // an empty drive is not for Windows to ask about
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)))
        return 1;
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&controls);

    std::wstring own(32768u, L'\0');
    own.resize(GetModuleFileNameW(nullptr, own.data(), static_cast<DWORD>(own.size())));
    const Path home = Path(own).parent_path();
    const auto info = readGameInfo(readText(home / "game" / "game.txt"));
    const std::string content = readText(home / "game" / "fixes.bin");
    auto fixes = content.empty() ? std::vector<FixedFile>{} : readFixes({content.begin(), content.end()});
    const bool spanish = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_SPANISH;
    if (!info || !fixes)
    {
        MessageBoxW(nullptr, filled((spanish ? kSpanish : kEnglish).noProgram, {L"game"}).c_str(), L"PS2Recomp", MB_ICONERROR);
        return 1;
    }

    Path image, player;
    bool quiet = false;
    int count = 0;
    wchar_t **const words = CommandLineToArgvW(GetCommandLineW(), &count);
    for (int i = 1; i < count; ++i)
    {
        if (std::wstring_view(words[i]) == L"--play")
            quiet = true;
        else if (std::wstring_view(words[i]) == L"--player" && i + 1 < count)
            player = std::filesystem::absolute(words[++i]);
        else
            image = std::filesystem::absolute(words[i]);
    }
    LocalFree(words);
    const std::wstring title = wide(info->title);
    if (player.empty())
        player = playerFolder(home, title);
    if (player.empty())
        return 1;

    // Only one at a time for each folder: the second one brings the first to the front.
    const std::string name = hexOf(sha256(player.c_str(), player.native().size() * sizeof(wchar_t)));
    const HANDLE only = CreateMutexW(nullptr, FALSE, (L"PS2XLauncher " + wide(name)).c_str());
    if (only != nullptr && GetLastError() == ERROR_ALREADY_EXISTS)
    {
        AllowSetForegroundWindow(ASFW_ANY);
        PostMessageW(FindWindowW(kClass, nullptr), kWake, 0u, 0);
        return 0;
    }

    Launcher window(*info, std::move(*fixes), hexOf(sha256(content.data(), content.size())), home, player, quiet);
    if (!image.empty())
        window.setImage(image);
    if (!window.open(title))
        return 1;
    MSG message;
    while (GetMessageW(&message, nullptr, 0u, 0u) > 0)
    {
        if (IsDialogMessageW(GetAncestor(message.hwnd, GA_ROOT), &message))
            continue;
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    window.finish();
    CoUninitialize();
    return 0;
}
