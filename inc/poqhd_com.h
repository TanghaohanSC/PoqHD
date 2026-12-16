/*
 * PoqHD: an owning COM pointer (C++).
 *
 * Holds one reference: released when the pointer is reset, assigned or
 * destroyed, taken (AddRef) when copied. Used where a raw pointer is: it
 * converts to the interface pointer, so it can be passed and called through
 * as one. An out parameter is filled through put(), which releases what was
 * held first; an array of one through addr(), which does not.
 *
 * What lives as long as the process is made by poqhd_static and never
 * destroyed: no destructor runs at exit, where releasing D3D objects (under
 * the loader lock, the other threads gone) can hang it.
 */
#ifndef POQHD_COM_H
#define POQHD_COM_H

#include <cstddef>
#include <new>
#include <unknwn.h>

template <class T> class com_ptr
{
public:
    com_ptr() = default;
    com_ptr(std::nullptr_t) {}
    com_ptr(const com_ptr& o) : p_(o.p_) { if (p_) p_->AddRef(); }
    com_ptr(com_ptr&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    ~com_ptr() { reset(); }

    /* takes over a reference the caller already holds */
    static com_ptr attach(T* p) { com_ptr r; r.p_ = p; return r; }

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

    /* another interface of the same object */
    template <class U> com_ptr<U> as(REFIID iid) const
    {
        com_ptr<U> r;

        if (p_)
            p_->QueryInterface(iid, r.put_void());

        return r;
    }

private:
    T* p_ = nullptr;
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