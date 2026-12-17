/*
 * The shaders compiled when the DLL is built, which carries their bytecode:
 *
 *   hlslc <file.hlsl> <out.h> entry:target ...
 *
 * writes an array for each entry, g_shader_<entry>. The compiler is Windows'
 * own (d3dcompiler_47.dll), the one fxc is a front end to.
 */
#include <windows.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <span>
#include <string>

using Microsoft::WRL::ComPtr;

int main(int argc, char** argv)
{
    if (argc < 4)
    {
        std::cerr << "usage: hlslc file.hlsl out.h entry:target ...\n";
        return 2;
    }

    const std::filesystem::path source = argv[1], target = argv[2];
    std::string out = std::format("/* made from {} by hlslc: not to be edited */\n", source.filename().string());

    for (const std::string entry : std::span(argv + 3, argc - 3))
    {
        const size_t colon = entry.find(':');
        const std::string name = entry.substr(0, colon), model = entry.substr(colon + 1);
        ComPtr<ID3DBlob> code, messages;
        const HRESULT result = D3DCompileFromFile(source.c_str(), nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE, name.c_str(), model.c_str(),
            D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS, 0, &code, &messages);

        if (messages)
            std::cerr << static_cast<const char*>(messages->GetBufferPointer());

        if (FAILED(result))
        {
            std::cerr << std::format("hlslc: {} ({}) failed {:08X}\n", name, model, static_cast<unsigned>(result));
            return 1;
        }

        const std::span bytes(static_cast<const unsigned char*>(code->GetBufferPointer()), code->GetBufferSize());

        out += std::format("\ninline constexpr unsigned char g_shader_{}[] = {{", name);

        for (size_t i = 0; i < bytes.size(); i++)
            out += std::format("{}{},", i % 24 ? "" : "\n    ", bytes[i]);

        out += "\n};\n";
    }

    if (!(std::ofstream(target, std::ios::binary) << out))
    {
        std::cerr << std::format("hlslc: {} can not be written\n", target.string());
        return 1;
    }

    return 0;
}
