/*
 * The files the game reads (fopen in POQ.exe and EasyRPG.dll, the streams of
 * POQ.exe). Its tables and dialog layouts (text in GBK, XOR 0x78), its scenes
 * and its list of picture libraries can be given to it changed: it reads a
 * temporary file, gone when it closes it; its own files are left as they are.
 */
#pragma once

namespace files
{

void init();

}
