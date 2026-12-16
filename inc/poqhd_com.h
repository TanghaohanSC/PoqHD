/*
 * PoqHD: ownership in C++ (the renderer).
 *
 *  - com_ptr: one reference to a COM object, released when the pointer is
 *    reset, assigned or destroyed, taken (AddRef) when copied;
 *  - heap_array: memory from malloc, freed the same way (moved, not copied);
 *  - win_handle: a Windows handle, closed the same way.
 *
 * Each is used where the raw pointer or handle is: it converts to it, so it
 * is passed and called through as one. An out parameter is filled through
 * put(), which lets go of what was held first; com_ptr's addr() gives the
 * pointer as an array of one (Set calls) and lets go of nothing.
 *
 * What lives as long as the process is made by poqhd_static and never
 * destroyed: no destructor runs at exit, where releasing D3D objects (under
 * the loader lock, the other threads gone) can hang it.
 *
 * Built without exceptions: allocation failures are results (alloc() is
 * FALSE), as in the C code around.
 */
#ifndef POQHD_COM_H
#define POQHD_COM_H

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <new>
#include <windows.h>
#include <unknwn.h>

template <class T> class com_ptr
{
public:
    com_ptr() = default;
    com_ptr(std::nullptr_t) {}
    com_ptr(const com_ptr& o) : p_(o.p_) { if (p_) p_->AddRef(); }
    com_ptr(com_ptr&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    ~com_ptr() { reset(); }

    com_ptr& operator=(const com_ptr& o)
    {
        if (o.p_)
            o.p_->AddRef();

        reset();
        p_ = o.p_;
        return *this;
    }

    com_ptr& operator=(com_ptr&& o) noexcept
    {
        if (this != &o)
        {
            reset();
            p_ = o.p_;
            o.p_ = nullptr;
        }

        return *this;
    }

    com_ptr& operator=(std::nullptr_t) { reset(); return *this; }

    void reset()
    {
        T* p = p_;
        p_ = nullptr;

        if (p)
            p->Release();
    }

    T* get() const { return p_; }
    T* operator->() const { return p_; }
    operator T*() const { return p_; }

    /* for a function that returns an interface through T** */
    T** put() { reset(); return &p_; }
    void** put_void() { return (void**)put(); }

    /* the pointer as an array of one (Set calls): nothing released */
    T* const* addr() const { return &p_; }

private:
    T* p_ = nullptr;
};

template <class T> class heap_array
{
public:
    heap_array() = default;
    heap_array(const heap_array&) = delete;
    heap_array& operator=(const heap_array&) = delete;
    heap_array(heap_array&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    ~heap_array() { reset(); }

    heap_array& operator=(heap_array&& o) noexcept
    {
        if (this != &o)
        {
            reset();
            p_ = o.p_;
            o.p_ = nullptr;
        }

        return *this;
    }

    /* n elements, uninitialised (what was held is freed); FALSE: none */
    bool alloc(size_t n)
    {
        reset();
        p_ = static_cast<T*>(malloc(n * sizeof(T)));
        return p_ != nullptr;
    }

    /* n elements, zeroed */
    bool alloc_zero(size_t n)
    {
        reset();
        p_ = static_cast<T*>(calloc(n, sizeof(T)));
        return p_ != nullptr;
    }

    void reset()
    {
        free(p_);
        p_ = nullptr;
    }

    /* the memory handed on (to be freed with free by its new owner) */
    T* release()
    {
        T* p = p_;
        p_ = nullptr;
        return p;
    }

    T* get() const { return p_; }
    T* operator->() const { return p_; }
    operator T*() const { return p_; }

private:
    T* p_ = nullptr;
};

class win_handle
{
public:
    win_handle() = default;
    explicit win_handle(HANDLE h) : h_(h) {}
    win_handle(const win_handle&) = delete;
    win_handle& operator=(const win_handle&) = delete;
    ~win_handle() { reset(); }

    win_handle& operator=(HANDLE h)
    {
        reset();
        h_ = h;
        return *this;
    }

    void reset()
    {
        if (h_ && h_ != INVALID_HANDLE_VALUE)
            CloseHandle(h_);

        h_ = nullptr;
    }

    HANDLE get() const { return h_; }
    operator HANDLE() const { return h_; }

private:
    HANDLE h_ = nullptr;
};

/*
 * The one object of type T, made in static storage that is never destroyed
 * (no operator new either: that would bring in the C++ runtime's exceptions
 * and unwinder). Call once per type, to initialise a reference.
 */
template <class T> T& poqhd_static()
{
    alignas(T) static unsigned char storage[sizeof(T)];
    return *::new (storage) T();
}

#endif
