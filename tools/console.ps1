# A line for the engine's command line of PoqHD's development build (src/dev/console.hpp),
# and what the log has of its answer:
#
#   .\console.ps1 'flag shuijingshaguai'
#   .\console.ps1 'goto 秦殇/雁门关/ROOM/水井'
param([Parameter(Mandatory, Position = 0)][string]$Line, [int]$WaitMs = 1200)

Add-Type @'
using System;
using System.Runtime.InteropServices;
using System.Text;

public static class PoqConsole
{
    [StructLayout(LayoutKind.Sequential)]
    struct Data { public IntPtr id; public int size; public IntPtr bytes; }

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    static extern IntPtr FindWindowExW(IntPtr parent, IntPtr after, string type, string title);

    [DllImport("user32.dll")]
    static extern IntPtr SendMessageTimeoutW(IntPtr window, uint message, IntPtr wp, ref Data data, uint flags, uint ms, out IntPtr result);

    /* null: sent; else why not */
    public static string Send(string line)
    {
        IntPtr window = FindWindowExW(new IntPtr(-3) /* HWND_MESSAGE */, IntPtr.Zero, "PoqHD console", null);

        if (window == IntPtr.Zero)
            return "no console: the game is not running, has loaded no game yet, or is not the development build";

        byte[] text = Encoding.UTF8.GetBytes(line);
        GCHandle pinned = GCHandle.Alloc(text, GCHandleType.Pinned);

        try
        {
            Data data = new Data { size = text.Length, bytes = pinned.AddrOfPinnedObject() };
            IntPtr result;

            return SendMessageTimeoutW(window, 0x4A /* WM_COPYDATA */, IntPtr.Zero, ref data, 2 /* SMTO_ABORTIFHUNG */, 5000, out result) == IntPtr.Zero
                ? "the game did not take the line (it does not answer)" : null;
        }
        finally
        {
            pinned.Free();
        }
    }
}
'@

$game = Get-Process POQ -ErrorAction SilentlyContinue | Select-Object -First 1
$log = if ($game) { Join-Path (Split-Path $game.Path) 'poqhd.log' }
$read = if ($log -and (Test-Path $log)) { (Get-Item $log).Length } else { 0 }

if ($why = [PoqConsole]::Send($Line)) { Write-Error $why; exit 1 }

Start-Sleep -Milliseconds $WaitMs

if ($log)
{
    $file = [IO.File]::Open($log, 'Open', 'Read', 'ReadWrite,Delete')

    try
    {
        [void]$file.Seek($read, 'Begin')
        (New-Object IO.StreamReader $file, ([Text.Encoding]::UTF8)).ReadToEnd() -split "`n" | Where-Object { $_ -match 'console:' } | ForEach-Object { $_.TrimEnd() }
    }
    finally
    {
        $file.Dispose()
    }
}
