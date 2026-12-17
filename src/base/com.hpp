/*
 * PoqHD: ownership of COM objects and handles, the Windows Implementation
 * Library's (wil/com.h, wil/resource.h). Built without exceptions: a COM
 * pointer's calls give their HRESULT.
 */
#pragma once

#include <windows.h>
#include <unknwn.h>

#include <type_traits>      /* before wil's: its own __decay takes the name from the compiler's, which libc++ uses */

#include <wil/com.h>
#include <wil/resource.h>

template <class T> using com_ptr = wil::com_ptr_nothrow<T>;
