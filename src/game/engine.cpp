#include "game/engine.hpp"

#include "base/log.hpp"
#include "base/patch.hpp"

#include <algorithm>
#include <span>
#include <string_view>

namespace engine
{

namespace
{

/* the addresses below are from its base, in the build of the Steam release */
BYTE* g_engine;

constexpr DWORD built = 0x61BC3F72, image_size = 0x81A000;

bool is_the_build()
{
    const auto& headers = at<IMAGE_NT_HEADERS>(g_engine, at<IMAGE_DOS_HEADER>(g_engine).e_lfanew);

    return headers.FileHeader.TimeDateStamp == built && headers.OptionalHeader.SizeOfImage == image_size;
}

bool starts_with(DWORD address, std::span<const BYTE> bytes)
{
    return std::ranges::equal(bytes, std::span(g_engine + address, bytes.size()));
}

/*
 * A text by its number, of a .dlg file (the names of things: name.dlg; what
 * is said of them). A file kept in memory (the file's modes 1 and 2) gives
 * the text at the number without a look at how many it has: a thing made of
 * a table row with no name's number (-1) ended the game there. A file read
 * text by text (mode 0) has the look, and for a number it has not gives no
 * text and 0, which those who ask are written for: so here.
 */
using Text = int __thiscall(void* file, int number, void* text);
using Empty = void __thiscall(void* text);

constexpr DWORD text_address = 0x8590, empty_address = 0xD230;
constexpr BYTE text_prologue[] = { 0x55, 0x8B, 0xEC, 0x8B, 0xD1, 0x8B, 0x82, 0x94, 0x00, 0x00, 0x00, 0x83, 0xF8, 0x02 };
constexpr BYTE empty_prologue[] = { 0x56, 0x8B, 0xF1, 0x8B, 0x06, 0x85, 0xC0, 0x74, 0x10, 0x3D };
constexpr int file_mode = 0x94, file_texts = 0x98;

Text* g_text;

int __thiscall text(void* file, int number, void* to)
{
    if (at<int>(file, file_mode) == 0 || static_cast<unsigned>(number) < at<unsigned>(file, file_texts))
        return g_text(file, number, to);

    reinterpret_cast<Empty*>(g_engine + empty_address)(to);
    return 0;
}

bool check_texts()
{
    if (!starts_with(text_address, text_prologue) || !starts_with(empty_address, empty_prologue))
        return false;

    g_text = patch::detour(g_engine + text_address, text_prologue, text);
    return g_text;
}

/* code as it is, and as it is to be */
struct Code
{
    std::string_view what;
    DWORD address;
    std::span<const BYTE> from, to;
};

/*
 * What a person hands over. A script that buys all one has of a thing
 * counts them (CountTeam, 0x4AD90: the things of the person and the
 * companions whose name begins with the one asked for, in a slot below 200),
 * pays for that many, and has them taken (Remove, 0x3E160). Remove took
 * those with the very name in a slot from 0 to 199 as an unsigned number:
 * not the one held on the cursor, which is the person's still, in slot -1.
 * 北地郡's hunter paid for a wolf's bone held so and left it, time after
 * time. Remove takes what was counted: the name compared as the count does
 * (the engine's "begins with", 0xDF90, in place of the comparison written
 * out there), the slot as a signed number. Twice: the person's things, the
 * companions'.
 */
constexpr BYTE compare[][14] = {
    { 0x8B, 0x4D, 0x0C, 0x0F, 0x1F, 0x80, 0x00, 0x00, 0x00, 0x00, 0x8A, 0x10, 0x3A, 0x11 },
    { 0x8B, 0x4D, 0x0C, 0x8A, 0x10, 0x3A, 0x11, 0x75, 0x1A, 0x84, 0xD2, 0x74, 0x12, 0x8A },
};

/* push [ebp+0xC]; push eax; call 0xDF90; add esp, 8; jmp <test eax, eax> */
constexpr BYTE begins_with[][14] = {
    { 0xFF, 0x75, 0x0C, 0x50, 0xE8, 0xC1, 0xFD, 0xFC, 0xFF, 0x83, 0xC4, 0x08, 0xEB, 0x21 },
    { 0xFF, 0x75, 0x0C, 0x50, 0xE8, 0x82, 0xFC, 0xFC, 0xFF, 0x83, 0xC4, 0x08, 0xEB, 0x1A },
};

/* cmp edi, 199; ja / jg <the next thing> */
constexpr BYTE slot_unsigned[] = { 0x81, 0xFF, 0xC7, 0x00, 0x00, 0x00, 0x77 };
constexpr BYTE slot_signed[] = { 0x81, 0xFF, 0xC7, 0x00, 0x00, 0x00, 0x7F };

const Code removal[] = {
    { "Remove: a person's things by name", 0x3E1C6, compare[0], begins_with[0] },
    { "Remove: a person's things by slot", 0x3E1F9, slot_unsigned, slot_signed },
    { "Remove: the companions' things by name", 0x3E305, compare[1], begins_with[1] },
    { "Remove: the companions' things by slot", 0x3E331, slot_unsigned, slot_signed },
};

constexpr DWORD begins_with_address = 0xDF90;
constexpr BYTE begins_with_prologue[] = { 0x55, 0x8B, 0xEC, 0xFF, 0x75, 0x0C, 0xFF, 0x75, 0x08, 0xE8 };

/* all of it or none */
bool correct(std::span<const Code> all)
{
    if (!std::ranges::all_of(all, [](const Code& code) { return starts_with(code.address, code.from); }))
        return false;

    return std::ranges::all_of(all, [](const Code& code) { return patch::write(g_engine + code.address, code.to); });
}

/* half of it would take what was not counted */
bool correct_removal()
{
    return starts_with(begins_with_address, begins_with_prologue) && correct(removal);
}

/*
 * The experience of a kill, shared (0x574E0). Each of the team in the room
 * has a weight and gets the weights' part of the whole: the one who killed
 * 1.2, a companion max(0.05, 1 - 0.05 for each level between it and the
 * killed), the person 1, or with the killed above the person what was
 * written as 1 - max(0.05, 0.05 for each level): nothing at 20 levels, less
 * than nothing beyond. A person kept at a low level, whose companion killed
 * what was 21 levels above or more, lost experience at each such kill; and
 * with less than none was at once of level 99, the level being found
 * (0x26D30) by comparing the experience with each level's as unsigned
 * numbers. The person's weight is as the companions': max(1, 20 - levels)
 * times 0.05, what it was up to 19 levels; the numbers are compared as signed
 * ones.
 *
 * In the code replaced, eax is the killed's level, ecx the person's (not
 * read after), xmm1 0.05, and the weight is stored from xmm0 just after. The
 * four bytes between the two parts are the address of 1.0 as the loader left
 * it: it stays, the operand of a load into ecx.
 */
constexpr BYTE weight_before[] = {
    0x2B, 0xC1,                         /* sub eax, ecx */
    0x66, 0x0F, 0x6E, 0xC0,             /* movd xmm0, eax */
    0x0F, 0x5B, 0xC0,                   /* cvtdq2ps xmm0, xmm0 */
    0xF3, 0x0F, 0x59, 0xC1,             /* mulss xmm0, xmm1 */
    0xF3, 0x0F, 0x5F, 0xC8,             /* maxss xmm1, xmm0 */
    0xF3, 0x0F, 0x10, 0x05,             /* movss xmm0, [1.0] */
};
constexpr BYTE weight_before_end[] = { 0xF3, 0x0F, 0x5C, 0xC1 };    /* subss xmm0, xmm1 */

constexpr BYTE weight[] = {
    0x2B, 0xC8,                         /* sub ecx, eax */
    0x8D, 0x41, 0x14,                   /* lea eax, [ecx + 20] */
    0x6A, 0x01, 0x59,                   /* push 1; pop ecx */
    0x3B, 0xC1,                         /* cmp eax, ecx */
    0x0F, 0x4C, 0xC1,                   /* cmovl eax, ecx */
    0x66, 0x0F, 0x6E, 0xC0,             /* movd xmm0, eax */
    0x0F, 0x5B, 0xC0,                   /* cvtdq2ps xmm0, xmm0 */
    0xB9,                               /* mov ecx, <the address> */
};
constexpr BYTE weight_end[] = { 0xF3, 0x0F, 0x59, 0xC1 };           /* mulss xmm0, xmm1 */

/* jb / jl <no level gained>; jae / jge <the next level> (what follows each is as it was) */
constexpr BYTE level_below[][4] = { { 0x72, 0x60, 0x8B, 0x0D }, { 0x7C, 0x60, 0x8B, 0x0D } };
constexpr BYTE level_reached[][4] = { { 0x73, 0xF2, 0x85, 0xF6 }, { 0x7D, 0xF2, 0x85, 0xF6 } };

const Code experience[] = {
    { "a kill's experience: the person's weight", 0x57C89, weight_before, weight },
    { "a kill's experience: the person's weight", 0x57CA2, weight_before_end, weight_end },
    { "a level's experience: below it", 0x26D97, level_below[0], level_below[1] },
    { "a level's experience: reached", 0x26DAC, level_reached[0], level_reached[1] },
};

bool made(std::string_view what, bool done)
{
    if (!done)
        log_line("engine: {} is not as expected, left as it is", what);

    return done;
}

}

BYTE* base()
{
    return g_engine;
}

void init()
{
    g_engine = reinterpret_cast<BYTE*>(GetModuleHandleW(L"EasyRPG.dll"));

    if (!g_engine || !is_the_build())
    {
        log_line("engine: EasyRPG.dll is not the one the corrections are for, left as it is");
        g_engine = nullptr;
        return;
    }

    const int corrections = made("a text by its number", check_texts()) + made("what Remove takes", correct_removal()) +
        made("a kill's experience", correct(experience));

    log_line("engine: {} corrections", corrections);
}

}
