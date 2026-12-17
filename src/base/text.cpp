#include "base/text.hpp"

#include <windows.h>

std::string encode(std::wstring_view text, unsigned code_page)
{
    const int n = static_cast<int>(text.size());
    std::string out(WideCharToMultiByte(code_page, 0, text.data(), n, nullptr, 0, nullptr, nullptr), 0);

    WideCharToMultiByte(code_page, 0, text.data(), n, out.data(), static_cast<int>(out.size()), nullptr, nullptr);
    return out;
}

std::wstring decode(std::string_view text, unsigned code_page)
{
    const int n = static_cast<int>(text.size());
    std::wstring out(MultiByteToWideChar(code_page, 0, text.data(), n, nullptr, 0), 0);

    MultiByteToWideChar(code_page, 0, text.data(), n, out.data(), static_cast<int>(out.size()));
    return out;
}
