// Made by port.py from the main mod's source for game 2.31. Change the main source and run it again. Addresses in comments are game 2.5's.
#pragma once

#include <Windows.h>

#include <cstdint>

namespace build
{
// The exe's link time stamp says which game build is running.
inline bool IsThisGame()
{
    const auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    return reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew)->FileHeader.TimeDateStamp == 0x68AF45EA;
}

// The main source asks this where 2.51 differs. 2.31 has the shape of 2.5.
constexpr bool Is251()
{
    return false;
}

class Address
{
public:
    constexpr Address(uintptr_t a231)
        : m_rva(a231)
    {
    }
    constexpr operator uintptr_t() const
    {
        return m_rva;
    }
    constexpr bool Exists() const
    {
        return m_rva != 0;
    }

private:
    uintptr_t m_rva;
};
} // namespace build
