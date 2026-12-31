#ifndef PS2_BUTTON_TEXTURES_H
#define PS2_BUTTON_TEXTURES_H

#include "runtime/ps2_key_bindings.h"

#include <array>
#include <cstdint>

namespace ps2_host
{
    // One of the game's textures with a picture of a button of the console, and in what part of it. The game draws them in its texts, its
    // classes and its menus.
    struct ButtonTexture
    {
        uint64_t holds; // see GpuRenderer::setTexturePictures
        int button;     // a PadAction, or a stick
        uint8_t columns, rows, left, top, right, bottom;
    };
    inline constexpr int kLeftStick = 100, kRightStick = 101;

    // Those of Bully (SLUS-21269).
    inline constexpr std::array<ButtonTexture, 35> kButtonTextures = {{
        // HUDELEMS.TXD: the texts and the menus.
        {0x6aa15fb94e5f5725ull, static_cast<int>(PadAction::Cross), 32u, 32u, 1u, 1u, 31u, 31u},
        {0x93ef330916cac92bull, static_cast<int>(PadAction::Square), 32u, 32u, 1u, 1u, 31u, 31u},
        {0xb39a0e36876654a5ull, static_cast<int>(PadAction::Triangle), 32u, 32u, 1u, 1u, 31u, 31u},
        {0xbebf70da44982218ull, static_cast<int>(PadAction::Circle), 32u, 32u, 1u, 1u, 31u, 31u},
        {0xc5bccb40edbfbe35ull, static_cast<int>(PadAction::L1), 32u, 32u, 1u, 1u, 31u, 31u},
        {0x2c0043254a1033a3ull, static_cast<int>(PadAction::R1), 32u, 32u, 1u, 1u, 31u, 31u},
        {0xe8243c63fb64f336ull, static_cast<int>(PadAction::L2), 32u, 32u, 1u, 1u, 31u, 31u},
        {0x16b67f696b2d99dfull, static_cast<int>(PadAction::R2), 32u, 32u, 1u, 1u, 31u, 31u},
        {0x011b0262c6863970ull, static_cast<int>(PadAction::L3), 32u, 32u, 1u, 1u, 31u, 31u},
        {0x891d45de6fe3805eull, static_cast<int>(PadAction::R3), 32u, 32u, 1u, 1u, 31u, 31u},
        {0x9c9107a506c5aff1ull, static_cast<int>(PadAction::Start), 32u, 32u, 1u, 0u, 31u, 30u},
        {0x6a7608ca8c351fd7ull, static_cast<int>(PadAction::Select), 32u, 32u, 1u, 0u, 32u, 31u},
        {0x81c9381ecf34e618ull, static_cast<int>(PadAction::Up), 32u, 32u, 2u, 2u, 30u, 30u},
        {0xaf195604cfbe7962ull, static_cast<int>(PadAction::Down), 32u, 32u, 2u, 2u, 30u, 30u},
        {0xd52c4a4938f0b3c5ull, static_cast<int>(PadAction::Left), 32u, 32u, 2u, 2u, 30u, 30u},
        {0x1ca713324871d742ull, static_cast<int>(PadAction::Right), 32u, 32u, 2u, 2u, 30u, 30u},
        {0xf8122ed852303737ull, kLeftStick, 32u, 32u, 1u, 1u, 31u, 31u},
        {0x066f4f62cfd78370ull, kRightStick, 32u, 32u, 1u, 1u, 31u, 31u},
        // MG_Chem.txd and MG_KpUps.txd: what to press in the classes, and with the ball.
        {0x307935462568aad3ull, static_cast<int>(PadAction::Triangle), 64u, 64u, 2u, 2u, 62u, 62u},
        {0xf67a42f0594d6367ull, static_cast<int>(PadAction::Square), 64u, 64u, 2u, 2u, 62u, 62u},
        {0x980571c9d096fed4ull, static_cast<int>(PadAction::Circle), 64u, 64u, 2u, 2u, 62u, 62u},
        {0x55e5f3a90cb3f245ull, static_cast<int>(PadAction::Cross), 64u, 64u, 2u, 2u, 62u, 62u},
        {0x419a33b54fa1a578ull, static_cast<int>(PadAction::L1), 64u, 64u, 12u, 3u, 52u, 43u},
        {0x7d28f7ce77bcd2bfull, static_cast<int>(PadAction::R1), 64u, 64u, 12u, 3u, 52u, 43u},
        {0xbfbce12539a93bdcull, static_cast<int>(PadAction::L2), 64u, 64u, 6u, 6u, 58u, 58u},
        {0xe9208419c4ea6960ull, static_cast<int>(PadAction::R2), 64u, 64u, 6u, 6u, 58u, 58u},
        {0xcd24e0a1bd8b9b0eull, static_cast<int>(PadAction::L3), 64u, 64u, 2u, 2u, 62u, 62u},
        {0x055c1954c9d2d71dull, static_cast<int>(PadAction::R3), 64u, 64u, 2u, 2u, 62u, 62u},
        {0x368ef7f685e0a147ull, static_cast<int>(PadAction::R3), 64u, 64u, 2u, 2u, 62u, 62u},
        {0x27610567fd1fdc34ull, static_cast<int>(PadAction::Up), 64u, 64u, 4u, 4u, 60u, 60u},
        {0x486bc0bcc2833dbdull, static_cast<int>(PadAction::Down), 64u, 64u, 4u, 4u, 60u, 60u},
        {0xdd459dcdb324f49bull, static_cast<int>(PadAction::Left), 64u, 64u, 4u, 4u, 60u, 60u},
        {0x0d8cdd17e76444c4ull, static_cast<int>(PadAction::Right), 64u, 64u, 4u, 4u, 60u, 60u},
        {0x000a99ba08f2714dull, kLeftStick, 64u, 64u, 2u, 2u, 62u, 62u},
        {0xfff0a6fc28ef5007ull, kRightStick, 64u, 64u, 2u, 2u, 62u, 62u},
    }};
}

#endif // PS2_BUTTON_TEXTURES_H
