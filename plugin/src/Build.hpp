// Which game build is running, and the addresses that differ between builds. Everything in Main.cpp names the 2.5 address; on 2.51
// `Address` values and the tables in Main.cpp give the other one. Unknown builds keep 2.5's, and every byte check then refuses.
#pragma once

#include <Windows.h>

#include <cstdint>

namespace build
{
constexpr uint32_t kStamp251 = 0x6B0DCF48; // the exe's link time stamp

inline bool Is251()
{
    static const bool is = [] {
        const auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        return reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew)->FileHeader.TimeDateStamp == kStamp251;
    }();
    return is;
}

// An address in the exe, on each build. 0 for 2.51 means there is none: a comparison with it never matches, and code that would
// read or call it checks `Exists` first.
class Address
{
public:
    Address(uintptr_t a25, uintptr_t a251)
        : m_rva(Is251() ? a251 : a25)
    {
    }
    operator uintptr_t() const
    {
        return m_rva;
    }
    bool Exists() const
    {
        return m_rva != 0;
    }

private:
    uintptr_t m_rva;
};
} // namespace build
