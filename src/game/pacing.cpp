/*
 * The game runs its logic in fixed 16 ms ticks (62.5 Hz) and draws one frame
 * per tick. On a 60 Hz display 2.5 frames a second are never shown, on 120 Hz
 * every 25th frame is shown once instead of twice: scrolling hitches about
 * every 0.4 s. The setting picks how this is handled:
 *
 *   standard  the newest frame is shown at each refresh,
 *   variable  variable refresh (G-Sync / FreeSync): frames are presented the
 *             moment they are done (DXGI tearing support), the display
 *             refreshes in step with the game at 62.5 Hz,
 *   locked    the clock of the game's main loop advances 16 ms per refresh
 *             (per 2 refreshes on 120 Hz, ...), so every frame is shown for
 *             the same time. The game runs at refresh / 62.5 speed (60 Hz:
 *             96%); at a rate where that is more than 6% off (75, 144 Hz)
 *             the clock stays real time, as with standard. A window that
 *             covers the display has it at a rate that can be locked to
 *             meanwhile (window.cpp).
 *
 * The main loop (0xAD9F50) loads timeGetTime once into edi and uses it for the
 * tick base, the tick test and its own profiling, nothing else: replacing that
 * single load gives the loop its own clock without touching any other timing
 * (music, animations, network). The tick base is a static of the loop's, set
 * to the time at its first pass: only then are there ticks to lock.
 *
 * Between ticks the loop sleeps the milliseconds that are left to the next.
 * Those are its clock's, which a locked one counts 4% slower than Sleep does
 * (60 Hz), and Sleep is a millisecond early as often as late: the loop woke
 * before the tick was due, and drew the frame it had again. Its wait is until
 * the tick is due by its own clock, on a timer that is as fine as that.
 */
#include "game/pacing.hpp"

#include "base/com.hpp"
#include "base/config.hpp"
#include "base/log.hpp"
#include "base/patch.hpp"
#include "window/window.hpp"

#include <dxgi.h>
#include <timeapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <thread>

namespace pacing
{

namespace
{

using namespace std::chrono_literals;

constexpr DWORD clock_load = 0x49F71;       /* mov edi, [timeGetTime] */
constexpr DWORD clock_import = 0x557DB8;
constexpr DWORD tick_base = 0x262808;       /* the time of the last tick, advanced 16 ms per tick */
constexpr DWORD tick_base_guard = 0x26280C; /* of that static: 0 not set yet, -1 being set */
constexpr DWORD guard_load = 0x49F7A;       /* mov eax, [the guard] */
constexpr DWORD wait_call = 0x49FA8;        /* call [Sleep]: the time left to the next tick */
constexpr DWORD wait_import = 0x5576C4;
constexpr double tick = 16;                 /* ms, as all times here */

double now()
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

/* the display's refreshes, followed with a small phase locked loop */
class Display
{
public:
    /* one was waited for and came now */
    void refreshed(double time)
    {
        if (state == State::none)
        {
            state = State::one;
            last = time;
            return;
        }

        if (state == State::one)
        {
            state = State::measured;
            period = time - last;
            last = time;
            count++;
        }
        else if (double late = time - (last + period); std::abs(late) < period * 0.25)
        {
            /* on time: followed slowly, the wake-up's jitter averages out */
            last += period + late * 0.1;
            period += late * 0.01;
            count++;
            good++;
            missed = 0;
        }
        else
        {
            /*
             * Some missed: those that passed counted. A gap that is no run of
             * them, or misses again and again (another rate, a multiple of
             * the old one): measured anew.
             */
            double passed = std::floor((time - last) / period + 0.5);

            if (passed >= 1 && passed < 10 && ++missed < 3)
                count += static_cast<long long>(passed);
            else
                *this = { .state = State::one, .count = count, .hz = hz, .per_tick = per_tick, .told = told };

            last = time;
            good = 0;
        }

        if (double rate = 1000 / period; state == State::measured && std::abs(rate - hz) > 0.5)
        {
            hz = rate;
            per_tick = refreshes_a_tick(rate);

            /* (said once for a rate, not for every half Hz it is measured at) */
            if (per_tick)
                told = 0;
            else if (std::abs(rate - told) > 2)
            {
                told = rate;
                log_line("pacing: {:.0f} Hz is too far from 62.5 to lock to, the clock stays real time", hz);
            }
        }
    }

    /* another display, or none */
    void lost() { state = State::none; good = 0; }

    bool steady() const { return state == State::measured && good >= 30 && per_tick; }

    /* the ticks it has shown time for, continuous */
    double ticks(double time) const
    {
        /* the refreshes waited for come late or not at all (minimized, display off): it does not run ahead */
        return (static_cast<double>(count) + std::min((time - last) / period, 2.0)) / per_tick;
    }

    enum class State { none, one, measured } state = State::none;
    double last = 0;            /* when the last came, as followed */
    double period = 0;
    long long count = 0;
    int good = 0, missed = 0;   /* in a row as expected, not so */
    double hz = 0;
    int per_tick = 0;           /* refreshes a tick, 0: it would change the speed by more than 6% */
    double told = 0;            /* the rate last said to be none to lock to */
};

std::mutex g_mutex;             /* over the display */
Display g_display;
std::atomic<bool> g_locked;

/* the loop's clock now (g_mutex held) */
double clock_now()
{
    /* offset + the time, or the ticks shown, since anchor */
    static double last = timeGetTime(), offset = last, anchor = now();

    int guard = at<int>(exe, tick_base_guard);
    bool locked = g_config.pacing == Pacing::locked && g_display.steady() && guard != 0 && guard != -1;
    double position = locked ? g_display.ticks(now()) * tick : now();

    if (locked != g_locked)
    {
        /* from one to the other without a jump */
        g_locked = locked;
        anchor = position;
        offset = last;

        if (locked)
        {
            /*
             * The next tick just after a refresh, so the frame drawn in it is
             * done by the following one: due a twentieth past it. The next:
             * after those the loop is behind by, which it makes up at once.
             */
            double base = at<DWORD>(exe, tick_base);

            anchor = (std::ceil(g_display.ticks(now()) * g_display.per_tick) + 0.05) / g_display.per_tick * tick;
            offset = base + (std::floor(std::max(last - base, 0.0) / tick) + 1) * tick;
        }

        log_line("pacing: clock {}", locked ? "locked to the display" : "real time");
    }

    /* never backwards (the anchor may lie a little ahead) */
    last = std::max(last, offset + position - anchor);
    return last;
}

/* the game loop's timeGetTime */
DWORD WINAPI clock()
{
    std::lock_guard lock(g_mutex);

    return static_cast<DWORD>(static_cast<long long>(clock_now()));
}

/* the game loop's Sleep until its next tick */
void WINAPI wait(DWORD ms)
{
    static const wil::unique_handle timer(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS));

    /*
     * Again where the display's pace was other than expected; not for long
     * whatever its clock does (a display that is off shows no ticks): the
     * loop takes the window's messages too.
     */
    for (int i = 0; i < 3; i++)
    {
        double left;

        {
            std::lock_guard lock(g_mutex);

            left = at<DWORD>(exe, tick_base) + tick - clock_now();

            /* (of the display's time, as the clock counts it) */
            if (g_locked)
                left *= g_display.per_tick * g_display.period / tick;
        }

        LARGE_INTEGER due = { .QuadPart = -std::llround(std::min(left, 2 * tick) * 10000) };

        if (left <= 0)
            return;

        if (!timer || !SetWaitableTimer(timer.get(), &due, 0, nullptr, nullptr, FALSE))
        {
            Sleep(ms);
            return;
        }

        WaitForSingleObject(timer.get(), INFINITE);
    }
}

/* the output that shows a monitor */
com_ptr<IDXGIOutput> output_of(HMONITOR monitor)
{
    com_ptr<IDXGIFactory1> factory;
    com_ptr<IDXGIAdapter> adapter;
    com_ptr<IDXGIOutput> output;
    DXGI_OUTPUT_DESC desc;

    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put()))))
        return nullptr;

    for (UINT a = 0; SUCCEEDED(factory->EnumAdapters(a, adapter.put())); a++)
        for (UINT o = 0; SUCCEEDED(adapter->EnumOutputs(o, output.put())); o++)
            if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor)
                return output;

    return nullptr;
}

/* the display's refreshes waited for while the clock is to be locked to them */
void follow_display()
{
    com_ptr<IDXGIOutput> output;
    HMONITOR monitor = nullptr;
    double checked = 0;

    auto lost = [&] {
        std::lock_guard lock(g_mutex);

        output.reset();
        g_display.lost();
    };

    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    for (;;)
    {
        HWND hwnd = window::handle();

        if (g_config.pacing != Pacing::locked || !hwnd)
        {
            lost();
            std::this_thread::sleep_for(100ms);
            continue;
        }

        /* the window may move to another display */
        if (!output || now() - checked > 2000)
        {
            HMONITOR shows = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);

            checked = now();

            if (!output || shows != monitor)
            {
                lost();
                output = output_of(shows);
                monitor = shows;
            }
        }

        /* none (display off, output gone): looked for again */
        if (!output || FAILED(output->WaitForVBlank()))
        {
            lost();
            std::this_thread::sleep_for(100ms);
            continue;
        }

        std::lock_guard lock(g_mutex);

        g_display.refreshed(now());
    }
}

}

bool locked()
{
    return g_locked;
}

int refreshes_a_tick(double rate)
{
    double ticks = 1000 / tick;
    int n = std::max(1, static_cast<int>(std::lround(rate / ticks)));

    return rate >= 30 && rate <= 1000 && std::abs(rate / n / ticks - 1) <= 0.06 ? n : 0;
}

void display_changed()
{
    std::lock_guard lock(g_mutex);

    g_display.lost();
}

void init()
{
    BYTE* load = exe + clock_load;
    BYTE* sleep = exe + wait_call;

    if (load[0] != 0x8B || load[1] != 0x3D || at<BYTE*>(load, 2) != exe + clock_import
        || exe[guard_load] != 0xA1 || at<BYTE*>(exe, guard_load + 1) != exe + tick_base_guard
        || sleep[0] != 0xFF || sleep[1] != 0x15 || at<BYTE*>(sleep, 2) != exe + wait_import)
    {
        log_line("pacing: the main loop is not as expected, its clock left as the game's");
        return;
    }

    /* mov edi, clock; nop */
    std::array<BYTE, 6> code = { 0xBF, 0, 0, 0, 0, 0x90 };

    at<DWORD>(code.data(), 1) = reinterpret_cast<DWORD>(clock);
    patch::write(load, code);

    /* call wait; nop */
    code = { 0xE8, 0, 0, 0, 0, 0x90 };
    at<DWORD>(code.data(), 1) = reinterpret_cast<DWORD>(wait) - reinterpret_cast<DWORD>(sleep + 5);
    patch::write(sleep, code);
    std::thread(follow_display).detach();
}

}
