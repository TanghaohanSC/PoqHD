#include "draw/gpu/plan.hpp"

#include "draw/gpu/buffers.hpp"

#include <bitset>
#include <unordered_map>
#include <utility>
#include <vector>

namespace draw::gpu
{

namespace
{

std::vector<Step> g_steps;
std::unordered_map<Buf, Size> g_created;        /* by the operations so far */
std::bitset<max_buffers> g_over;                /* drawn over whole later, not read before that */

Size size_of(Buf b)
{
    const auto created = g_created.find(b);

    return created == g_created.end() ? buffer(b).size : created->second;
}

bool holds(const Rect16& r, Size size)
{
    return r.holds({ 0, 0, static_cast<i16>(size.w), static_cast<i16>(size.h) });
}

/* an operation that draws its whole buffer, opaque (a buffer drawn: large enough for it) */
bool covers(const Head* h)
{
    if (h->kind == Kind::fill)
        return holds(reinterpret_cast<const OpFill*>(h)->r, size_of(h->dst));

    if (h->kind != Kind::draw)
        return false;

    const auto& op = *reinterpret_cast<const OpDraw*>(h);

    if (!op.src || op.mode.cover != Cover::all || op.mode.blend != Blend::replace)
        return false;

    const Size from = size_of(op.src), size = size_of(h->dst);
    const Rect16 place = { op.dx, op.dy, static_cast<i16>(op.dx + from.w), static_cast<i16>(op.dy + from.h) };

    return holds(op.clip, size) && holds(place, size);
}

/* the buffer an operation draws from; 0: none */
Buf source(const Head* h)
{
    switch (h->kind)
    {
    case Kind::draw:
        return reinterpret_cast<const OpDraw*>(h)->src;

    case Kind::stretch:
        return reinterpret_cast<const OpStretch*>(h)->src;

    default:
        return 0;
    }
}

/* the operations in memory, one after another */
template <class Visit> void each(std::span<const std::byte> operations, Visit visit)
{
    for (size_t at = 0; at < operations.size();)
    {
        auto* h = reinterpret_cast<const Head*>(operations.data() + at);

        visit(h);
        at += h->size;
    }
}

/* what a present shows: its buffer, and what its frame's routed operations draw from */
void read_by_present(size_t present, std::span<const std::byte> routed)
{
    g_over.reset(g_steps[present].h->dst);

    for (size_t i = present; i--;)
    {
        const Head* h = g_steps[i].h;

        if (h->kind == Kind::present)
            return;

        if (h->route)
            g_over.reset(source(h));
    }

    each(routed, [](const Head* h) { g_over.reset(source(h)); });
}

}

std::span<const Step> plan(std::span<const std::unique_ptr<Chunk>> chunks, bool shown, std::span<const std::byte> routed)
{
    g_steps.clear();
    g_created.clear();
    g_over.reset();

    for (const auto& c : chunks)
    {
        each({ c->data, c->used }, [](const Head* h) {
            if (h->kind == Kind::create)
                g_created[h->dst] = { reinterpret_cast<const OpCreate*>(h)->w, reinterpret_cast<const OpCreate*>(h)->h_ };

            g_steps.push_back({ h, !h->route && covers(h), true });
        });
    }

    /* from the last back: what each buffer is needed for is known when its operations are met */
    for (size_t i = g_steps.size(); i--;)
    {
        Step& s = g_steps[i];
        const Buf dst = s.h->dst;

        switch (s.h->kind)
        {
        case Kind::create:
        case Kind::release:
            g_over.set(dst);
            break;

        case Kind::present:
            s.needed = std::exchange(shown, false);

            if (s.needed)
                read_by_present(i, routed);

            break;

        case Kind::shot:
        case Kind::pull:
        case Kind::check:
            g_over.reset(dst);
            break;

        case Kind::hold:
        case Kind::table:
        case Kind::grid:
            break;

        default:
            /* (a routed one is executed at its present) */
            if (s.h->route)
                break;

            s.needed = !g_over[dst];

            if (!s.needed)
                break;

            if (s.whole)
                g_over.set(dst);

            g_over.reset(source(s.h));
        }
    }

    return g_steps;
}

}
