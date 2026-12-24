#Requires -Version 5
# Integration tests for convey.
# Drives the real convey.exe over loopback and checks byte round-trips.
[CmdletBinding()]
param(
    [string]$Convey = (Join-Path $PSScriptRoot '..' | Join-Path -ChildPath 'convey.exe'),
    [string]$Filter = '*'
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

if (-not (Test-Path $Convey)) {
    Write-Host "convey.exe not found at '$Convey'; build it first."
    exit 2
}
$Convey = (Resolve-Path $Convey).Path

#region Helpers
$script:failures = 0
function Assert-Equal($expected, $actual, $name) {
    if ($expected -ceq $actual) {
        Write-Host "PASS: $name"
    } else {
        Write-Host "FAIL: $name"
        Write-Host "  expected: '$expected'"
        Write-Host "  actual:   '$actual'"
        $script:failures++
    }
}

function Get-FreePort {
    $l = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, 0)
    $l.Start()
    try { return $l.Server.LocalEndPoint.Port } finally { $l.Stop() }
}

function Stop-Proc($p) {
    if ($p -and -not $p.HasExited) {
        $p | Stop-Process -Force -ErrorAction SilentlyContinue
    }
}

function Read-Text($stream, $count, $ms) {
    $buf = New-Object byte[] $count
    $task = $stream.ReadAsync($buf, 0, $count)
    if (-not $task.Wait($ms)) { return $null }
    return [System.Text.Encoding]::ASCII.GetString($buf, 0, $task.Result)
}

# Native helpers isolate console input and target Ctrl+Break at convey.
if (-not ([System.Management.Automation.PSTypeName]'ConveyCtrl').Type) {
    Add-Type -Namespace Convey -Name Ctrl -MemberDefinition @'
[StructLayout(LayoutKind.Sequential)]
struct STARTUPINFO {
    public int cb; public string lpReserved, lpDesktop, lpTitle;
    public int dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute, dwFlags;
    public short wShowWindow, cbReserved2; public IntPtr lpReserved2, hStdInput, hStdOutput, hStdError;
}
[StructLayout(LayoutKind.Sequential)]
struct PROCESS_INFORMATION { public IntPtr hProcess, hThread; public int dwProcessId, dwThreadId; }
[StructLayout(LayoutKind.Sequential)]
struct SECURITY_ATTRIBUTES { public int nLength; public IntPtr lpSecurityDescriptor; public bool bInheritHandle; }

[DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
static extern bool CreateProcess(string app, string cmd, IntPtr pa, IntPtr ta, bool inherit, uint flags, IntPtr env, string cwd, ref STARTUPINFO si, out PROCESS_INFORMATION pi);
[DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
static extern IntPtr CreateFile(string name, uint access, uint share, ref SECURITY_ATTRIBUTES sa, uint disp, uint flags, IntPtr tmpl);
[DllImport("kernel32.dll", SetLastError=true)] static extern bool GenerateConsoleCtrlEvent(uint ev, uint pgid);
[DllImport("kernel32.dll", SetLastError=true)] static extern uint WaitForSingleObject(IntPtr h, uint ms);
[DllImport("kernel32.dll", SetLastError=true)] static extern bool GetExitCodeProcess(IntPtr h, out uint code);
[DllImport("kernel32.dll", SetLastError=true)] static extern bool CloseHandle(IntPtr h);
[DllImport("kernel32.dll", SetLastError=true)] static extern bool TerminateProcess(IntPtr h, uint code);

[StructLayout(LayoutKind.Sequential)]
struct COORD { public short x, y; }
[StructLayout(LayoutKind.Sequential)]
struct STARTUPINFOEX { public STARTUPINFO si; public IntPtr attributes; }

[DllImport("kernel32.dll", SetLastError=true)]
static extern bool CreatePipe(out Microsoft.Win32.SafeHandles.SafeFileHandle read, out Microsoft.Win32.SafeHandles.SafeFileHandle write, IntPtr attrs, uint size);
[DllImport("kernel32.dll")] static extern int CreatePseudoConsole(COORD size, IntPtr input, IntPtr output, uint flags, out IntPtr console);
[DllImport("kernel32.dll")] static extern void ClosePseudoConsole(IntPtr console);
[DllImport("kernel32.dll", SetLastError=true)]
static extern bool InitializeProcThreadAttributeList(IntPtr list, int count, int flags, ref IntPtr size);
[DllImport("kernel32.dll", SetLastError=true)]
static extern bool UpdateProcThreadAttribute(IntPtr list, uint flags, IntPtr attr, IntPtr value, IntPtr size, IntPtr prev, IntPtr result);
[DllImport("kernel32.dll")] static extern void DeleteProcThreadAttributeList(IntPtr list);
[DllImport("kernel32.dll", SetLastError=true)] static extern IntPtr GetStdHandle(int stream);
[DllImport("kernel32.dll", SetLastError=true)] static extern bool SetStdHandle(int stream, IntPtr handle);
[DllImport("kernel32.dll", EntryPoint="CreateProcessW", CharSet=CharSet.Unicode, SetLastError=true)]
static extern bool CreateConsoleProcess(string app, System.Text.StringBuilder cmd, IntPtr pa, IntPtr ta,
    bool inherit, uint flags, IntPtr env, string cwd, ref STARTUPINFOEX si, out PROCESS_INFORMATION pi);

static PROCESS_INFORMATION StartConsoleProcess(string app, string args, IntPtr console)
{
    IntPtr size = IntPtr.Zero;
    InitializeProcThreadAttributeList(IntPtr.Zero, 1, 0, ref size);
    IntPtr list = Marshal.AllocHGlobal(size);
    bool initialized = false;
    try {
        initialized = InitializeProcThreadAttributeList(list, 1, 0, ref size);
        if (!initialized ||
            !UpdateProcThreadAttribute(list, 0, new IntPtr(0x00020016), console, new IntPtr(IntPtr.Size), IntPtr.Zero, IntPtr.Zero))
            throw new System.ComponentModel.Win32Exception();

        var si = new STARTUPINFOEX();
        si.si.cb = Marshal.SizeOf(typeof(STARTUPINFOEX));
        si.attributes = list;
        string shell = System.IO.Path.Combine(Environment.SystemDirectory, "cmd.exe");
        // Start from a known non-UTF-8 console code page.
        var cmd = new System.Text.StringBuilder("cmd.exe /d /s /c \"chcp 437 >nul && \"" + app + "\" " + args + "\"");
        // A redirected test runner must not supply its standard handles to the test console.
        int[] streams = { -10, -11, -12 };
        var saved = new IntPtr[streams.Length];
        int changed = 0;
        try {
            for (; changed < streams.Length; ++changed) {
                saved[changed] = GetStdHandle(streams[changed]);
                if (!SetStdHandle(streams[changed], IntPtr.Zero))
                    throw new System.ComponentModel.Win32Exception();
            }
            PROCESS_INFORMATION pi;
            if (!CreateConsoleProcess(shell, cmd, IntPtr.Zero, IntPtr.Zero, false, 0x00080000, IntPtr.Zero, null, ref si, out pi))
                throw new System.ComponentModel.Win32Exception();
            CloseHandle(pi.hThread);
            return pi;
        } finally {
            while (changed > 0) {
                --changed;
                SetStdHandle(streams[changed], saved[changed]);
            }
        }
    } finally {
        if (initialized) DeleteProcThreadAttributeList(list);
        Marshal.FreeHGlobal(list);
    }
}

public static int RunWithConsole(string app, string args, Action test, out string output)
{
    Microsoft.Win32.SafeHandles.SafeFileHandle inputRead, inputWrite, outputRead, outputWrite;
    if (!CreatePipe(out inputRead, out inputWrite, IntPtr.Zero, 0))
        throw new System.ComponentModel.Win32Exception();
    using (inputRead)
    using (inputWrite) {
        if (!CreatePipe(out outputRead, out outputWrite, IntPtr.Zero, 0))
            throw new System.ComponentModel.Win32Exception();
        using (outputRead)
        using (outputWrite)
        using (var reader = new System.IO.FileStream(outputRead, System.IO.FileAccess.Read))
        using (var captured = new System.IO.MemoryStream()) {
            IntPtr console;
            int hr = CreatePseudoConsole(new COORD { x = 120, y = 30 }, inputRead.DangerousGetHandle(), outputWrite.DangerousGetHandle(), 0, out console);
            Marshal.ThrowExceptionForHR(hr);
            var pi = new PROCESS_INFORMATION();
            int result = -1;
            var drain = reader.CopyToAsync(captured);
            try {
                pi = StartConsoleProcess(app, args, console);
                inputRead.Dispose();
                outputWrite.Dispose();
                test();
                uint code;
                if (WaitForSingleObject(pi.hProcess, 3000) == 0 && GetExitCodeProcess(pi.hProcess, out code))
                    result = (int)code;
            } finally {
                if (pi.hProcess != IntPtr.Zero) {
                    if (WaitForSingleObject(pi.hProcess, 0) != 0) TerminateProcess(pi.hProcess, 1);
                    CloseHandle(pi.hProcess);
                }
                ClosePseudoConsole(console);
            }
            if (!drain.Wait(3000)) throw new TimeoutException("Timed out draining the test console.");
            output = System.Text.Encoding.UTF8.GetString(captured.ToArray());
            return result;
        }
    }
}

public static int RunBreakExit(string app, string cmdline, string outFile, int startupMs, int waitMs)
{
    var sa = new SECURITY_ATTRIBUTES(); sa.nLength = Marshal.SizeOf(typeof(SECURITY_ATTRIBUTES)); sa.bInheritHandle = true;
    IntPtr hNul = CreateFile("NUL", 0x80000000, 3, ref sa, 3, 0, IntPtr.Zero);
    IntPtr hOut = CreateFile(outFile, 0x40000000, 3, ref sa, 2, 0, IntPtr.Zero);
    var si = new STARTUPINFO(); si.cb = Marshal.SizeOf(typeof(STARTUPINFO));
    si.dwFlags = 0x100; si.hStdInput = hNul; si.hStdOutput = hOut; si.hStdError = hOut;
    PROCESS_INFORMATION pi;
    string full = "\"" + app + "\" " + cmdline;
    bool ok = CreateProcess(null, full, IntPtr.Zero, IntPtr.Zero, true, 0x200, IntPtr.Zero, null, ref si, out pi);
    CloseHandle(hNul); CloseHandle(hOut);
    if (!ok) return -2;
    System.Threading.Thread.Sleep(startupMs);
    GenerateConsoleCtrlEvent(1, (uint)pi.dwProcessId);
    uint w = WaitForSingleObject(pi.hProcess, (uint)waitMs);
    int result;
    if (0 == w) { uint code; GetExitCodeProcess(pi.hProcess, out code); result = (int)code; }
    else { TerminateProcess(pi.hProcess, 1); result = -1; }
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return result;
}
'@
}
#endregion

#region TCP transport
function Test-HelpCommands {
    # --help points at --help-keys, which lists the runtime session commands
    $outFile = [System.IO.Path]::GetTempFileName()
    $p = Start-Process -FilePath $Convey -ArgumentList "--help" `
        -RedirectStandardOutput $outFile -PassThru -NoNewWindow -Wait
    $out = [System.IO.File]::ReadAllText($outFile)
    Assert-Equal $true ($out -match '--help-keys') '--help points at --help-keys'
    Assert-Equal $true ($out -cmatch '--timestamp-mode MODE \[off\][ \t]+Timestamp mode: off, local, elapsed\.') '--help lists timestamp modes and the default'
    $helpLines = $out -split '\r?\n'
    $flowLine = $helpLines -cmatch '^ +--flow-control MODE \[none\][ \t]+Flow control:'
    $formatLine = $helpLines -cmatch '^ +--timestamps \[=FORMAT\][ \t]+Show local timestamps\. Use iso8601 or a strftime pattern\.$'
    Assert-Equal 1 $flowLine.Count '--help lists flow control on one line'
    Assert-Equal 1 $formatLine.Count '--help lists local timestamp formats on one line'
    if ($formatLine.Count -eq 1 -and $flowLine.Count -eq 1) {
        Assert-Equal ($flowLine[0].IndexOf('Flow control:')) ($formatLine[0].IndexOf('Show local timestamps.')) '--help aligns the timestamp description with flow control'
    }
    Assert-Equal $false ($out -match '--timestamp-format') '--help does not list a separate timestamp format switch'
    Remove-Item $outFile -ErrorAction SilentlyContinue

    $keysFile = [System.IO.Path]::GetTempFileName()
    $p = Start-Process -FilePath $Convey -ArgumentList "--help-keys" `
        -RedirectStandardOutput $keysFile -PassThru -NoNewWindow -Wait
    $keys = [System.IO.File]::ReadAllText($keysFile)
    Assert-Equal 0 $p.ExitCode '--help-keys exits cleanly'
    Assert-Equal $true ($keys -match 'escape key') '--help-keys lists the session commands'
    Assert-Equal $true ($keys -match 'q\s+quit') '--help-keys shows the command keys'
    Remove-Item $keysFile -ErrorAction SilentlyContinue
}

function Test-ListPorts {    # --list-serial-ports enumerates serial ports (or reports none) and exits cleanly
    $outFile = [System.IO.Path]::GetTempFileName()
    $p = Start-Process -FilePath $Convey -ArgumentList "--list-serial-ports" `
        -RedirectStandardOutput $outFile -PassThru -NoNewWindow -Wait
    $out = [System.IO.File]::ReadAllText($outFile)
    Assert-Equal 0 $p.ExitCode '--list-serial-ports exits cleanly'
    Assert-Equal $true ($out -match 'COM\d+|No serial ports found') '--list-serial-ports prints ports or a notice'
    Remove-Item $outFile -ErrorAction SilentlyContinue
}

function Test-SendFile {
    # --send-file streams a file to the target after connecting, paced per line
    $port = Get-FreePort
    $sf = [System.IO.Path]::GetTempFileName()
    [System.IO.File]::WriteAllText($sf, "line1`nline2`n")
    $inFile = [System.IO.Path]::GetTempFileName()
    $outFile = [System.IO.Path]::GetTempFileName()
    $sendLog = [System.IO.Path]::GetTempFileName()

    $p = Start-Process -FilePath $Convey `
        -ArgumentList "tcp-listen:$port", "--no-xterm", "--send-file", $sf, "--send-delay", "5", "--crlf", "--log-send", $sendLog `
        -RedirectStandardInput $inFile -RedirectStandardOutput $outFile -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        Start-Sleep -Milliseconds 500
        $got = Read-Text $client.GetStream() 64 3000
        $client.Close()
    } finally {
        Stop-Proc $p
        $null = $p.WaitForExit(3000)
    }
    Assert-Equal "line1`r`nline2`r`n" $got '--send-file streams the file with the chosen line endings'
    Assert-Equal $got ([System.IO.File]::ReadAllText($sendLog)) '--log-send captures the file bytes sent'
    Remove-Item $sf, $inFile, $outFile, $sendLog -ErrorAction SilentlyContinue
}

function Test-SendFileReconnect {
    $file = [System.IO.Path]::GetTempFileName()
    [System.IO.File]::WriteAllText($file, "first`nsecond`n")
    $listener = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, 0)
    $proc = $null
    try {
        $listener.Start()
        $port = $listener.Server.LocalEndPoint.Port
        $psi = [System.Diagnostics.ProcessStartInfo]::new()
        $psi.FileName = $Convey
        $psi.Arguments = "tcp:127.0.0.1:$port --no-xterm --reconnect --send-file `"$file`" --send-delay 2000"
        $psi.UseShellExecute = $false
        $psi.RedirectStandardInput = $true
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError = $true
        $proc = [System.Diagnostics.Process]::Start($psi)

        $first = $listener.AcceptTcpClientAsync()
        if (-not $first.Wait(5000)) { Assert-Equal 'accepted' 'timeout' 'file reconnect: first connection'; return }
        try {
            Assert-Equal "first`n" (Read-Text $first.Result.GetStream() 32 3000) 'file reconnect: transfer starts on the first connection'
        } finally {
            $first.Result.Dispose()
        }

        $second = $listener.AcceptTcpClientAsync()
        if (-not $second.Wait(5000)) { Assert-Equal 'accepted' 'timeout' 'file reconnect: replacement connection'; return }
        try {
            Assert-Equal '' ([string](Read-Text $second.Result.GetStream() 32 3000)) 'file reconnect: replacement connection gets no file bytes'
            Assert-Equal $false $proc.HasExited 'file reconnect: replacement session stays open'
        } finally {
            $second.Result.Dispose()
        }
    } finally {
        Stop-Proc $proc
        if ($proc) { $null = $proc.WaitForExit(3000) }
        Remove-Item -LiteralPath $file
        $listener.Stop()
    }

    $err = $proc.StandardError.ReadToEnd()
    Assert-Equal $true $err.Contains('send canceled for') 'file reconnect: transfer cancellation is reported'
}

function Test-SendInit {
    # --send-init sends a decoded string to the target on connect
    $port = Get-FreePort
    $inFile = [System.IO.Path]::GetTempFileName()
    $outFile = [System.IO.Path]::GetTempFileName()
    $sendLog = [System.IO.Path]::GetTempFileName()

    $p = Start-Process -FilePath $Convey `
        -ArgumentList "tcp-listen:$port", "--no-xterm", "--send-init", "hi\r\n", "--log-send", $sendLog `
        -RedirectStandardInput $inFile -RedirectStandardOutput $outFile -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        Start-Sleep -Milliseconds 300
        $got = Read-Text $client.GetStream() 16 3000
        $client.Close()
    } finally {
        Stop-Proc $p
        $null = $p.WaitForExit(3000)
    }
    Assert-Equal "hi`r`n" $got '--send-init sends the decoded string on connect'
    Assert-Equal $got ([System.IO.File]::ReadAllText($sendLog)) '--log-send captures the init string'
    Remove-Item $inFile, $outFile, $sendLog -ErrorAction SilentlyContinue
}

function Test-Expect {
    # --exit-on exits 0 as soon as the pattern appears in the received stream
    $port = Get-FreePort
    $psi = [System.Diagnostics.ProcessStartInfo]::new()
    $psi.FileName = $Convey
    $psi.Arguments = "tcp-listen:$port --no-xterm --exit-on READY"
    $psi.UseShellExecute = $false
    $psi.RedirectStandardInput = $true
    $psi.RedirectStandardOutput = $true
    $proc = [System.Diagnostics.Process]::Start($psi)
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        $s = $client.GetStream()
        $b = [System.Text.Encoding]::ASCII.GetBytes("booting...`nREADY`n")
        $s.Write($b, 0, $b.Length); $s.Flush()
        $exited = $proc.WaitForExit(3000)
        Assert-Equal $true $exited '--exit-on exits on match'
        if ($exited) { Assert-Equal 0 $proc.ExitCode '--exit-on exits zero on match' }
        $client.Close()
    } finally {
        Stop-Proc $proc
    }
}

function Test-ExpectTimeout {
    # --exit-timeout exits non-zero when the pattern never appears
    $port = Get-FreePort
    $psi = [System.Diagnostics.ProcessStartInfo]::new()
    $psi.FileName = $Convey
    $psi.Arguments = "tcp-listen:$port --no-xterm --exit-on NEVER --exit-timeout 1"
    $psi.UseShellExecute = $false
    $psi.RedirectStandardInput = $true
    $psi.RedirectStandardOutput = $true
    $proc = [System.Diagnostics.Process]::Start($psi)
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        $exited = $proc.WaitForExit(4000)
        Assert-Equal $true $exited '--exit-timeout exits'
        if ($exited) { Assert-Equal 2 $proc.ExitCode '--exit-timeout exits non-zero' }
        $client.Close()
    } finally {
        Stop-Proc $proc
    }
}

function Test-ExpectReply {
    # --expect waits for a pattern and sends the paired --reply, then continues
    $port = Get-FreePort
    $sendLog = [System.IO.Path]::GetTempFileName()
    $psi = [System.Diagnostics.ProcessStartInfo]::new()
    $psi.FileName = $Convey
    $psi.Arguments = "tcp-listen:$port --no-xterm --expect login: --reply root\r --log-send `"$sendLog`""
    $psi.UseShellExecute = $false
    $psi.RedirectStandardInput = $true
    $psi.RedirectStandardOutput = $true
    $proc = [System.Diagnostics.Process]::Start($psi)
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        $s = $client.GetStream()
        $b = [System.Text.Encoding]::ASCII.GetBytes("login: ")
        $s.Write($b, 0, $b.Length); $s.Flush()
        $got = Read-Text $s 16 3000
        Assert-Equal "root`r" $got '--expect sends the reply on match'
        $client.Close()
        $null = $proc.WaitForExit(3000)
    } finally {
        Stop-Proc $proc
        $null = $proc.WaitForExit(3000)
    }
    Assert-Equal "root`r" ([System.IO.File]::ReadAllText($sendLog)) '--log-send captures the expect reply'
    Remove-Item $sendLog -ErrorAction SilentlyContinue
}

function Test-TcpListenRoundTrip {
    $port = Get-FreePort
    $toSocket = "from-stdin-" + ([guid]::NewGuid().ToString('N').Substring(0, 8))
    $toStdout = "from-socket-" + ([guid]::NewGuid().ToString('N').Substring(0, 8))
    $inFile = [System.IO.Path]::GetTempFileName()
    $outFile = [System.IO.Path]::GetTempFileName()
    [System.IO.File]::WriteAllText($inFile, $toSocket)

    $p = Start-Process -FilePath $Convey -ArgumentList "tcp-listen:$port", "--no-xterm" `
        -RedirectStandardInput $inFile -RedirectStandardOutput $outFile -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        $stream = $client.GetStream()

        Start-Sleep -Milliseconds 400
        $got = Read-Text $stream 256 3000
        Assert-Equal $toSocket $got 'tcp-listen: stdin -> socket'

        $bytes = [System.Text.Encoding]::ASCII.GetBytes($toStdout)
        $stream.Write($bytes, 0, $bytes.Length)
        $stream.Flush()
        Start-Sleep -Milliseconds 500
        $client.Close()
    } finally {
        Stop-Proc $p
    }

    Start-Sleep -Milliseconds 200
    $out = [System.IO.File]::ReadAllText($outFile)
    Assert-Equal $toStdout $out.Trim() 'tcp-listen: socket -> stdout'
    Remove-Item $inFile, $outFile -ErrorAction SilentlyContinue
}

function Test-TcpListenIPv6 {
    # The listener is dual-stack, so an IPv6 client must be accepted too.
    $port = Get-FreePort
    $payload = "ipv6-" + ([guid]::NewGuid().ToString('N').Substring(0, 8))
    $inFile = [System.IO.Path]::GetTempFileName()
    $outFile = [System.IO.Path]::GetTempFileName()
    [System.IO.File]::WriteAllText($inFile, $payload)

    $p = Start-Process -FilePath $Convey -ArgumentList "tcp-listen:$port", "--no-xterm" `
        -RedirectStandardInput $inFile -RedirectStandardOutput $outFile -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new([System.Net.Sockets.AddressFamily]::InterNetworkV6)
        $client.Connect([System.Net.IPAddress]::IPv6Loopback, $port)
        $stream = $client.GetStream()
        Start-Sleep -Milliseconds 400
        Assert-Equal $payload (Read-Text $stream 256 3000) 'tcp-listen: IPv6 client -> stdin -> socket'
        $client.Close()
    } finally {
        Stop-Proc $p
    }
    Remove-Item $inFile, $outFile -ErrorAction SilentlyContinue
}

function Test-UnixRoundTrip {
    # Two convey processes exchange data over an AF_UNIX socket, one listens
    # and one connects. PowerShell 5.1 has no AF_UNIX client, so convey plays
    # both ends.
    $sock = Join-Path $env:TEMP ("convey-" + [guid]::NewGuid().ToString('N').Substring(0, 8) + ".sock")
    $fromServer = "srv-" + ([guid]::NewGuid().ToString('N').Substring(0, 8))
    $fromClient = "cli-" + ([guid]::NewGuid().ToString('N').Substring(0, 8))
    $srvIn = [System.IO.Path]::GetTempFileName()
    $srvOut = [System.IO.Path]::GetTempFileName()
    $cliIn = [System.IO.Path]::GetTempFileName()
    $cliOut = [System.IO.Path]::GetTempFileName()
    [System.IO.File]::WriteAllText($srvIn, $fromServer)
    [System.IO.File]::WriteAllText($cliIn, $fromClient)
    Remove-Item $sock -ErrorAction SilentlyContinue

    $srv = Start-Process -FilePath $Convey -ArgumentList "unix-listen:$sock", "--no-xterm" `
        -RedirectStandardInput $srvIn -RedirectStandardOutput $srvOut -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $cli = Start-Process -FilePath $Convey -ArgumentList "unix:$sock", "--no-xterm" `
            -RedirectStandardInput $cliIn -RedirectStandardOutput $cliOut -PassThru -NoNewWindow
        try {
            Start-Sleep -Milliseconds 800
        } finally {
            Stop-Proc $cli
        }
    } finally {
        Stop-Proc $srv
    }

    Start-Sleep -Milliseconds 200
    Assert-Equal $fromServer ([System.IO.File]::ReadAllText($cliOut).Trim()) 'unix: server stdin -> client stdout'
    Assert-Equal $fromClient ([System.IO.File]::ReadAllText($srvOut).Trim()) 'unix: client stdin -> server stdout'
    Remove-Item $srvIn, $srvOut, $cliIn, $cliOut, $sock -ErrorAction SilentlyContinue
}
#endregion

#region Bridge
function Test-Bridge {
    $port = Get-FreePort
    $pipeName = "conveytest_" + ([guid]::NewGuid().ToString('N').Substring(0, 8))
    $p = Start-Process -FilePath $Convey `
        -ArgumentList "--bridge", "--pipe-server", "\\.\pipe\$pipeName", "tcp-listen:$port" `
        -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        foreach ($session in 1, 2) {
            $client = [System.Net.Sockets.TcpClient]::new()
            $pipe = [System.IO.Pipes.NamedPipeClientStream]::new('.', $pipeName, [System.IO.Pipes.PipeDirection]::InOut)
            try {
                $client.Connect('127.0.0.1', $port)
                $tcp = $client.GetStream()
                $pipe.Connect(3000)

                $a = "tcp-to-pipe`r`n"
                $ab = [System.Text.Encoding]::ASCII.GetBytes($a)
                $tcp.Write($ab, 0, $ab.Length)
                Assert-Equal $a (Read-Text $pipe 256 3000) "bridge session ${session}: tcp -> pipe"

                $b = "pipe-to-tcp`r`n"
                $bb = [System.Text.Encoding]::ASCII.GetBytes($b)
                $pipe.Write($bb, 0, $bb.Length)
                Assert-Equal $b (Read-Text $tcp 256 3000) "bridge session ${session}: pipe -> tcp"

                $client.Close()
                Assert-Equal '' (Read-Text $pipe 1 3000) "bridge session ${session}: TCP disconnect closes the pipe"
            } finally {
                $pipe.Dispose()
                $client.Dispose()
            }
        }
    } finally {
        Stop-Proc $p
    }
}
#endregion

#region Relay
function Test-Relay {
    # Relay two TCP listeners. Endpoint A is opened first, so connect to it
    # before endpoint B, then pump bytes both ways between the two clients.
    $p1 = Get-FreePort
    $p2 = Get-FreePort
    $psi = [System.Diagnostics.ProcessStartInfo]::new()
    $psi.FileName = $Convey
    $psi.Arguments = "--relay tcp-listen:$p1 tcp-listen:$p2"
    $psi.UseShellExecute = $false
    $p = [System.Diagnostics.Process]::Start($psi)
    try {
        Start-Sleep -Milliseconds 600
        $ca = [System.Net.Sockets.TcpClient]::new()
        $ca.Connect('127.0.0.1', $p1)
        $sa = $ca.GetStream()

        Start-Sleep -Milliseconds 400
        $cb = [System.Net.Sockets.TcpClient]::new()
        $cb.Connect('127.0.0.1', $p2)
        $sb = $cb.GetStream()
        Start-Sleep -Milliseconds 400

        $a = "a-to-b-" + ([guid]::NewGuid().ToString('N').Substring(0, 8))
        $ab = [System.Text.Encoding]::ASCII.GetBytes($a)
        $sa.Write($ab, 0, $ab.Length); $sa.Flush()
        Start-Sleep -Milliseconds 300
        Assert-Equal $a (Read-Text $sb 256 3000) 'relay: A -> B'

        $b = "b-to-a-" + ([guid]::NewGuid().ToString('N').Substring(0, 8))
        $bb = [System.Text.Encoding]::ASCII.GetBytes($b)
        $sb.Write($bb, 0, $bb.Length); $sb.Flush()
        Start-Sleep -Milliseconds 300
        Assert-Equal $b (Read-Text $sa 256 3000) 'relay: B -> A'

        $ca.Close()
        $exited = $p.WaitForExit(3000)
        Assert-Equal $true $exited 'relay: exits when one peer disconnects'
        if ($exited) {
            Assert-Equal 1 $p.ExitCode 'relay: preserves disconnect exit status'
            Assert-Equal '' (Read-Text $sb 1 3000) 'relay: one disconnect closes the other connection'
        }
        $cb.Close()
    } finally {
        Stop-Proc $p
    }
}

function Test-RelayPipe {
    $listener = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, 0)
    $listener.Start()
    $port = $listener.Server.LocalEndPoint.Port
    $pipeName = "conveytest_" + ([guid]::NewGuid().ToString('N').Substring(0, 8))
    $pipe = [System.IO.Pipes.NamedPipeClientStream]::new('.', $pipeName, [System.IO.Pipes.PipeDirection]::InOut)
    $p = $null
    try {
        $p = Start-Process -FilePath $Convey `
            -ArgumentList '--relay', "pipe-listen:\\.\pipe\$pipeName", "tcp:127.0.0.1:$port" `
            -PassThru -NoNewWindow
        $pipe.Connect(5000)
        $pending = $listener.AcceptTcpClientAsync()
        if (-not $pending.Wait(3000)) { Assert-Equal 'accepted' 'timeout' 'pipe relay: TCP endpoint connected'; return }
        try {
            $tcp = $pending.Result.GetStream()
            $sent = [System.Text.Encoding]::ASCII.GetBytes('pipe-to-tcp')
            $pipe.Write($sent, 0, $sent.Length)
            Assert-Equal 'pipe-to-tcp' (Read-Text $tcp 256 3000) 'pipe relay: pipe -> TCP'
            $recv = [System.Text.Encoding]::ASCII.GetBytes('tcp-to-pipe')
            $tcp.Write($recv, 0, $recv.Length)
            Assert-Equal 'tcp-to-pipe' (Read-Text $pipe 256 3000) 'pipe relay: TCP -> pipe'
        } finally {
            $pending.Result.Dispose()
        }
    } finally {
        $pipe.Dispose()
        Stop-Proc $p
        $listener.Stop()
    }
}
#endregion

#region Reconnect
function Test-TcpClientReconnect {
    # convey connects out with --reconnect; its stdin is an open, idle pipe.
    # Without the stdin-wake fix a worker would block there and the reconnect
    # would never happen, so this exercises patch #1 directly.
    $port = Get-FreePort
    $listener = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, $port)
    $listener.Start()

    $psi = [System.Diagnostics.ProcessStartInfo]::new()
    $psi.FileName = $Convey
    $psi.Arguments = "tcp:127.0.0.1:$port --reconnect --no-xterm"
    $psi.UseShellExecute = $false
    $psi.RedirectStandardInput = $true
    $psi.RedirectStandardOutput = $true
    $proc = [System.Diagnostics.Process]::Start($psi)
    try {
        $stdout = $proc.StandardOutput.BaseStream

        $t1 = $listener.AcceptTcpClientAsync()
        if (-not $t1.Wait(3000)) { Assert-Equal 'accepted' 'timeout' 'reconnect: first connection'; return }
        $c1 = $t1.Result
        $s1 = $c1.GetStream()
        $m1 = "first-conn"
        $b1 = [System.Text.Encoding]::ASCII.GetBytes($m1)
        $s1.Write($b1, 0, $b1.Length); $s1.Flush()
        Start-Sleep -Milliseconds 300
        Assert-Equal $m1 (Read-Text $stdout 256 3000) 'reconnect: first payload -> stdout'

        # Drop the peer; convey must reconnect and accept a second connection.
        $c1.Close()
        $t2 = $listener.AcceptTcpClientAsync()
        $ok = $t2.Wait(5000)
        Assert-Equal $true $ok 'reconnect: second connection accepted'
        if ($ok) {
            $c2 = $t2.Result
            $s2 = $c2.GetStream()
            $m2 = "second-conn"
            $b2 = [System.Text.Encoding]::ASCII.GetBytes($m2)
            $s2.Write($b2, 0, $b2.Length); $s2.Flush()
            Start-Sleep -Milliseconds 300
            Assert-Equal $m2 (Read-Text $stdout 256 3000) 'reconnect: second payload -> stdout'
            $c2.Close()
        }
    } finally {
        if (-not $proc.HasExited) { $proc.Kill() }
        $listener.Stop()
    }
}

function Test-ReconnectStatus {
    # After a dropped connection convey reports the reconnect on stderr
    $port = Get-FreePort
    $listener = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, $port)
    $listener.Start()

    $psi = [System.Diagnostics.ProcessStartInfo]::new()
    $psi.FileName = $Convey
    $psi.Arguments = "tcp:127.0.0.1:$port --reconnect --no-xterm"
    $psi.UseShellExecute = $false
    $psi.RedirectStandardInput = $true
    $psi.RedirectStandardError = $true
    $proc = [System.Diagnostics.Process]::Start($psi)
    try {
        $t1 = $listener.AcceptTcpClientAsync()
        if (-not $t1.Wait(3000)) { Assert-Equal 'accepted' 'timeout' 'reconnect status: first connection'; return }
        $c1 = $t1.Result
        Start-Sleep -Milliseconds 200
        $c1.Close()
        $t2 = $listener.AcceptTcpClientAsync()
        $ok = $t2.Wait(5000)
        Assert-Equal $true $ok 'reconnect status: second connection accepted'
        if ($ok) {
            $c2 = $t2.Result
            Start-Sleep -Milliseconds 300
            $err = Read-Text $proc.StandardError.BaseStream 256 3000
            Assert-Equal $true ($err -match 'reconnected') 'reconnect reported on stderr'
            $c2.Close()
        }
    } finally {
        if (-not $proc.HasExited) { $proc.Kill() }
        $listener.Stop()
    }
}

function Test-ConsoleReconnect {
    $listener = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, 0)
    $listener.Start()
    $port = $listener.Server.LocalEndPoint.Port
    $output = ''
    $symbol = [char]0x03A9
    try {
        $exit = [Convey.Ctrl]::RunWithConsole($Convey, "tcp:127.0.0.1:$port --reconnect --send-init ready --expect before --reply ack --expect after --reply ack --exit-on DONE", {
            $first = $listener.AcceptTcpClientAsync()
            if (-not $first.Wait(10000)) { Assert-Equal 'accepted' 'timeout' 'console reconnect: first connection'; return }
            try {
                $stream = $first.Result.GetStream()
                Assert-Equal 'ready' (Read-Text $stream 5 3000) 'console reconnect: first connection ready'
                $data = [System.Text.Encoding]::UTF8.GetBytes("${symbol}before")
                $stream.Write($data, 0, $data.Length)
                Assert-Equal 'ack' (Read-Text $stream 3 3000) 'console reconnect: first sequence received'
            } finally {
                $first.Result.Dispose()
            }

            $second = $listener.AcceptTcpClientAsync()
            if (-not $second.Wait(5000)) { Assert-Equal 'accepted' 'timeout' 'console reconnect: second connection'; return }
            try {
                $stream = $second.Result.GetStream()
                Assert-Equal 'ready' (Read-Text $stream 5 3000) 'console reconnect: second connection ready'
                $data = [System.Text.Encoding]::UTF8.GetBytes("${symbol}after")
                $stream.Write($data, 0, $data.Length)
                Assert-Equal 'ack' (Read-Text $stream 3 3000) 'console reconnect: second sequence received'
                $done = [System.Text.Encoding]::ASCII.GetBytes('DONE')
                $stream.Write($done, 0, $done.Length)
            } finally {
                $second.Result.Dispose()
            }
        }, [ref]$output)
        Assert-Equal 0 $exit 'console reconnect: exits normally'
        Assert-Equal $true $output.Contains("${symbol}before") 'console reconnect: UTF-8 output on first connection'
        $utf8Kept = $output.Contains("${symbol}after")
        Assert-Equal $true $utf8Kept 'console reconnect: UTF-8 output after reconnect'
        if (!$utf8Kept) { Write-Host $output.Replace([string][char]27, '<ESC>') }
    } catch [System.EntryPointNotFoundException] {
        Write-Host 'SKIP: console reconnect requires ConPTY.'
    } finally {
        $listener.Stop()
    }
}
#endregion

#region Console
function Test-ReadOnly {
    # Read only suppresses both stdin and automatic sends.
    $port = Get-FreePort
    $recv = "rx-" + ([guid]::NewGuid().ToString('N').Substring(0, 8))
    $inFile = [System.IO.Path]::GetTempFileName()
    $outFile = [System.IO.Path]::GetTempFileName()
    $errFile = [System.IO.Path]::GetTempFileName()
    [System.IO.File]::WriteAllText($inFile, "should-not-be-sent")

    $p = Start-Process -FilePath $Convey `
        -ArgumentList "tcp-listen:$port", "--no-xterm", "--read-only", "--send-file", $inFile, "--send-init", "init", "--expect", $recv, "--reply", "reply" `
        -RedirectStandardInput $inFile -RedirectStandardOutput $outFile -RedirectStandardError $errFile -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        $s = $client.GetStream()
        $b = [System.Text.Encoding]::ASCII.GetBytes($recv)
        $s.Write($b, 0, $b.Length); $s.Flush()
        $leaked = Read-Text $s 256 1200
        Assert-Equal '' ([string]$leaked) 'read only blocks stdin, file sends, init and replies'
        $client.Close()
    } finally {
        Stop-Proc $p
    }
    Start-Sleep -Milliseconds 200
    Assert-Equal $recv ([System.IO.File]::ReadAllText($outFile).Trim()) 'read only received bytes still reach stdout'
    $err = [System.IO.File]::ReadAllText($errFile)
    Assert-Equal $true $err.Contains('expect sequence complete') 'read only still matches the expected pattern'
    Remove-Item $inFile, $outFile, $errFile -ErrorAction SilentlyContinue
}

function Test-LocalEcho {
    # --local-echo echoes typed input to stdout even when the target is silent
    $port = Get-FreePort
    $inFile = [System.IO.Path]::GetTempFileName()
    [System.IO.File]::WriteAllText($inFile, "ping")
    $outFile = [System.IO.Path]::GetTempFileName()

    $p = Start-Process -FilePath $Convey `
        -ArgumentList "tcp-listen:$port", "--no-xterm", "--local-echo" `
        -RedirectStandardInput $inFile -RedirectStandardOutput $outFile -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        Start-Sleep -Milliseconds 500
        $client.Close()
    } finally {
        Stop-Proc $p
    }
    Start-Sleep -Milliseconds 200
    $out = [System.IO.File]::ReadAllText($outFile)
    Assert-Equal $true ($out -match 'ping') '--local-echo echoes typed input to stdout'
    Remove-Item $inFile, $outFile -ErrorAction SilentlyContinue
}

function Test-Timestamps {
    param([string]$Format)

    $port = Get-FreePort
    $inFile = [System.IO.Path]::GetTempFileName()
    $outFile = [System.IO.Path]::GetTempFileName()

    $options = @('--no-xterm')
    if ($Format) {
        $options += "--timestamps=`"$Format`""
    } else {
        $options += '--timestamps'
    }
    $options += "tcp-listen:$port"
    $p = Start-Process -FilePath $Convey -ArgumentList $options `
        -RedirectStandardInput $inFile -RedirectStandardOutput $outFile -PassThru -NoNewWindow
    $before = [DateTimeOffset]::UtcNow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        $s = $client.GetStream()
        $b = [System.Text.Encoding]::ASCII.GetBytes("hello`n")
        $s.Write($b, 0, $b.Length); $s.Flush()
        Start-Sleep -Milliseconds 600
        $client.Close()
    } finally {
        Stop-Proc $p
    }
    Start-Sleep -Milliseconds 200
    $out = [System.IO.File]::ReadAllText($outFile)
    if ($Format -eq 'iso8601') {
        $valid = $out -cmatch '^\[(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d[+-]\d\d:\d\d)\] hello\n$'
        Assert-Equal $true $valid 'ISO 8601 timestamp includes date, time, and UTC offset'
        if ($valid) {
            $stamp = [DateTimeOffset]::ParseExact($Matches[1], "yyyy-MM-dd'T'HH:mm:sszzz", [Globalization.CultureInfo]::InvariantCulture)
            Assert-Equal $true ($stamp -ge $before.AddSeconds(-1) -and $stamp -le [DateTimeOffset]::UtcNow) 'ISO 8601 timestamp represents the receipt time'
            Assert-Equal ([TimeZoneInfo]::Local.GetUtcOffset($stamp)) $stamp.Offset 'ISO 8601 timestamp uses the local UTC offset'
        }
    } elseif ($Format) {
        Assert-Equal $true ($out -cmatch '^\[date=\d{4}-\d\d-\d\d \d\d:\d\d %\] hello\n$') 'custom timestamps preserve spaces and expand strftime conversions'
    } else {
        Assert-Equal $true ($out -match '\[\d\d:\d\d:\d\d\] hello') 'timestamps prefix the received line'
    }
    Remove-Item $inFile, $outFile -ErrorAction SilentlyContinue
}

function Test-TimestampsIso8601 {
    Test-Timestamps -Format iso8601
}

function Test-TimestampsCustom {
    Test-Timestamps -Format 'date=%Y-%m-%d %H:%M %%'
}

function Test-TimestampsElapsed {
    $log = [System.IO.Path]::GetTempFileName()
    $listener = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, 0)
    $proc = $null
    try {
        $listener.Start()
        $port = $listener.Server.LocalEndPoint.Port
        $psi = [System.Diagnostics.ProcessStartInfo]::new()
        $psi.FileName = $Convey
        $psi.Arguments = "tcp:127.0.0.1:$port --reconnect --no-xterm --timestamp-mode elapsed --timestamps=iso8601 --log-recv `"$log`""
        $psi.UseShellExecute = $false
        $psi.RedirectStandardInput = $true
        $psi.RedirectStandardOutput = $true
        $proc = [System.Diagnostics.Process]::Start($psi)

        $previous = 2
        foreach ($payload in 'first', 'second') {
            $pending = $listener.AcceptTcpClientAsync()
            if (-not $pending.Wait(5000)) { Assert-Equal 'accepted' 'timeout' "elapsed timestamps: $payload connection"; return }
            try {
                if ($payload -eq 'first') { Start-Sleep -Milliseconds 2200 }
                $data = [System.Text.Encoding]::ASCII.GetBytes("$payload`n")
                $stream = $pending.Result.GetStream()
                $stream.Write($data, 0, $data.Length)
                $line = $proc.StandardOutput.ReadLineAsync()
                if (-not $line.Wait(3000)) { Assert-Equal $payload 'timeout' 'elapsed timestamps: received line'; return }
                $valid = $line.Result -cmatch "^\[\+(\d{2,}):(\d{2}):(\d{2})\] $payload$"
                Assert-Equal $true $valid "elapsed timestamps: $payload line has elapsed prefix"
                if ($valid) {
                    $seconds = 3600 * [int]$Matches[1] + 60 * [int]$Matches[2] + [int]$Matches[3]
                    Assert-Equal $true ($seconds -ge $previous) "elapsed timestamps: $payload line keeps session time"
                    $previous = $seconds
                }
            } finally {
                $pending.Result.Dispose()
            }
        }

        Stop-Proc $proc
        $null = $proc.WaitForExit(3000)
        Assert-Equal "first`nsecond`n" ([System.IO.File]::ReadAllText($log)) 'elapsed timestamps leave receive logs raw'
    } finally {
        Stop-Proc $proc
        $listener.Stop()
        Remove-Item -LiteralPath $log
    }
}

function Test-TimestampsToggle {
    foreach ($configured in $false, $true) {
        $listener = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, 0)
        $log = [System.IO.Path]::GetTempFileName()
        $proc = $null
        $client = $null
        try {
            $listener.Start()
            $port = $listener.Server.LocalEndPoint.Port
            $psi = [System.Diagnostics.ProcessStartInfo]::new()
            $psi.FileName = $Convey
            $psi.Arguments = "tcp:127.0.0.1:$port --no-xterm --log-recv `"$log`""
            if ($configured) { $psi.Arguments += ' --timestamps="year=%Y"' }
            $psi.UseShellExecute = $false
            $psi.RedirectStandardInput = $true
            $psi.RedirectStandardOutput = $true
            $proc = [System.Diagnostics.Process]::Start($psi)
            $pending = $listener.AcceptTcpClientAsync()
            if (-not $pending.Wait(5000)) { Assert-Equal 'accepted' 'timeout' 'timestamp toggle: connection'; return }
            $client = $pending.Result
            $stream = $client.GetStream()
            $inputStream = $proc.StandardInput.BaseStream
            $command = [byte[]](1, 0x74)
            $enabled = $configured
            $prefix = if ($configured) { '\[year=\d{4}\] ' } else { '\[\d\d:\d\d:\d\d\] ' }

            foreach ($payload in 'first', 'second', 'third') {
                if ($payload -ne 'first') {
                    $inputStream.Write($command, 0, $command.Length)
                    $inputStream.Flush()
                    $enabled = -not $enabled
                    $state = if ($enabled) { 'on' } else { 'off' }
                    $blank = $proc.StandardOutput.ReadLineAsync()
                    if (-not $blank.Wait(3000)) { Assert-Equal 'received' 'timeout' 'timestamp toggle: command output'; return }
                    $status = $proc.StandardOutput.ReadLineAsync()
                    if (-not $status.Wait(3000)) { Assert-Equal $state 'timeout' 'timestamp toggle: state'; return }
                    Assert-Equal "convey: timestamps $state" $status.Result 'timestamp toggle reports its state'
                }

                $ending = if ($enabled) { "`r" } else { "`n" }
                $data = [System.Text.Encoding]::ASCII.GetBytes("$payload$ending")
                $stream.Write($data, 0, $data.Length)
                $line = $proc.StandardOutput.ReadLineAsync()
                if (-not $line.Wait(3000)) { Assert-Equal $payload 'timeout' 'timestamp toggle: received line'; return }
                if ($enabled) {
                    Assert-Equal $true ($line.Result -cmatch "^${prefix}${payload}$") 'timestamp toggle uses the selected format when enabled'
                } else {
                    Assert-Equal $payload $line.Result 'timestamp toggle leaves output raw when disabled'
                }
            }

            $client.Dispose()
            Assert-Equal $true $proc.WaitForExit(3000) 'timestamp toggle: session exits after disconnect'
            if ($proc.HasExited) {
                $raw = if ($configured) { "first`rsecond`nthird`r" } else { "first`nsecond`rthird`n" }
                Assert-Equal $raw ([System.IO.File]::ReadAllText($log)) 'timestamp toggle leaves receive logs raw'
            }
        } finally {
            if ($client) { $client.Dispose() }
            Stop-Proc $proc
            if ($proc) { $null = $proc.WaitForExit(3000) }
            $listener.Stop()
            Remove-Item -LiteralPath $log
        }
    }
}

function Test-Hex {
    # hex renders the received stream as a hex dump
    $port = Get-FreePort
    $inFile = [System.IO.Path]::GetTempFileName()
    $outFile = [System.IO.Path]::GetTempFileName()

    $p = Start-Process -FilePath $Convey `
        -ArgumentList "tcp-listen:$port", "--no-xterm", "--hex" `
        -RedirectStandardInput $inFile -RedirectStandardOutput $outFile -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        $s = $client.GetStream()
        $b = [System.Text.Encoding]::ASCII.GetBytes("KD")
        $s.Write($b, 0, $b.Length); $s.Flush()
        Start-Sleep -Milliseconds 600
        $client.Close()
    } finally {
        Stop-Proc $p
    }
    Start-Sleep -Milliseconds 200
    $out = [System.IO.File]::ReadAllText($outFile)
    Assert-Equal $true ($out -match '00000000\s+4b 44') 'hex dump shows the offset and bytes'
    Assert-Equal $true ($out -match '\|KD\|') 'hex dump shows the ascii gutter'
    Remove-Item $inFile, $outFile -ErrorAction SilentlyContinue
}

function Test-CtrlAQuit {
    # ctrl-a q from the input stream quits convey cleanly once connected
    $port = Get-FreePort
    $inFile = [System.IO.Path]::GetTempFileName()
    [System.IO.File]::WriteAllBytes($inFile, [byte[]](1, 113))
    $outFile = [System.IO.Path]::GetTempFileName()

    $p = Start-Process -FilePath $Convey `
        -ArgumentList "tcp-listen:$port", "--no-xterm" `
        -RedirectStandardInput $inFile -RedirectStandardOutput $outFile -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        $exited = $p.WaitForExit(3000)
        Assert-Equal $true $exited 'ctrl-a q quits convey'
        $client.Close()
    } finally {
        Stop-Proc $p
    }
    Remove-Item $inFile, $outFile -ErrorAction SilentlyContinue
}

function Test-CustomEscape {
    # --escape remaps the command prefix; here ctrl-] q quits convey
    $port = Get-FreePort
    $inFile = [System.IO.Path]::GetTempFileName()
    [System.IO.File]::WriteAllBytes($inFile, [byte[]](0x1d, 0x71))
    $outFile = [System.IO.Path]::GetTempFileName()

    $p = Start-Process -FilePath $Convey `
        -ArgumentList "tcp-listen:$port", "--no-xterm", "--escape", "^]" `
        -RedirectStandardInput $inFile -RedirectStandardOutput $outFile -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        $exited = $p.WaitForExit(3000)
        Assert-Equal $true $exited 'custom escape quits convey'
        $client.Close()
    } finally {
        Stop-Proc $p
    }
    Remove-Item $inFile, $outFile -ErrorAction SilentlyContinue
}

function Test-CtrlABreak {
    # ctrl-a b over a non-serial transport reports that break needs a serial port
    $port = Get-FreePort
    $inFile = [System.IO.Path]::GetTempFileName()
    [System.IO.File]::WriteAllBytes($inFile, [byte[]](1, 98))
    $errFile = [System.IO.Path]::GetTempFileName()

    $p = Start-Process -FilePath $Convey `
        -ArgumentList "tcp-listen:$port", "--no-xterm" `
        -RedirectStandardInput $inFile -RedirectStandardError $errFile -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        Start-Sleep -Milliseconds 500
        $client.Close()
    } finally {
        Stop-Proc $p
    }
    Start-Sleep -Milliseconds 200
    $err = [System.IO.File]::ReadAllText($errFile)
    Assert-Equal $true ($err -match 'break is only supported on a serial port') 'ctrl-a b needs a serial port'
    Remove-Item $inFile, $errFile -ErrorAction SilentlyContinue
}

function Test-CtrlAModem {
    # ctrl-a m over a non-serial transport reports that it needs a serial port
    $port = Get-FreePort
    $inFile = [System.IO.Path]::GetTempFileName()
    [System.IO.File]::WriteAllBytes($inFile, [byte[]](1, 0x6d))
    $errFile = [System.IO.Path]::GetTempFileName()

    $p = Start-Process -FilePath $Convey `
        -ArgumentList "tcp-listen:$port", "--no-xterm" `
        -RedirectStandardInput $inFile -RedirectStandardError $errFile -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        Start-Sleep -Milliseconds 500
        $client.Close()
    } finally {
        Stop-Proc $p
    }
    Start-Sleep -Milliseconds 200
    $err = [System.IO.File]::ReadAllText($errFile)
    Assert-Equal $true ($err -match 'modem status is only supported on a serial port') 'ctrl-a m needs a serial port'
    Remove-Item $inFile, $errFile -ErrorAction SilentlyContinue
}

function Test-CtrlAUnknownCommand {
    # An unrecognized key after the escape warns and points at the ? list.
    $port = Get-FreePort
    $inFile = [System.IO.Path]::GetTempFileName()
    [System.IO.File]::WriteAllBytes($inFile, [byte[]](1, 0x2b))
    $errFile = [System.IO.Path]::GetTempFileName()

    $p = Start-Process -FilePath $Convey `
        -ArgumentList "tcp-listen:$port", "--no-xterm" `
        -RedirectStandardInput $inFile -RedirectStandardError $errFile -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        Start-Sleep -Milliseconds 500
        $client.Close()
    } finally {
        Stop-Proc $p
    }
    Start-Sleep -Milliseconds 200
    $err = [System.IO.File]::ReadAllText($errFile)
    Assert-Equal $true ($err -match "no command for '\+'") 'ctrl-a with an unknown key warns'
    Remove-Item $inFile, $errFile -ErrorAction SilentlyContinue
}

function Test-CtrlAMenu {
    # ctrl-a ? lists the commands and ctrl-a . prints the connection status
    $port = Get-FreePort
    $inFile = [System.IO.Path]::GetTempFileName()
    [System.IO.File]::WriteAllBytes($inFile, [byte[]](1, 0x3f, 1, 0x2e))
    $outFile = [System.IO.Path]::GetTempFileName()

    $p = Start-Process -FilePath $Convey `
        -ArgumentList "tcp-listen:$port", "--no-xterm" `
        -RedirectStandardInput $inFile -RedirectStandardOutput $outFile -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        Start-Sleep -Milliseconds 500
        $client.Close()
    } finally {
        Stop-Proc $p
    }
    Start-Sleep -Milliseconds 200
    $out = [System.IO.File]::ReadAllText($outFile)
    Assert-Equal $true ($out -match 'Session commands') 'ctrl-a ? lists the commands'
    Assert-Equal $true ($out.Contains("  t   toggle timestamps`r`n")) 'ctrl-a ? lists the timestamp toggle'
    Assert-Equal $true ($out -match 'connected') 'ctrl-a . shows the status'
    Assert-Equal $true ($out -match 'rx \d+, tx \d+, up ') 'ctrl-a . shows byte and uptime stats'
    # The console uses DISABLE_NEWLINE_AUTO_RETURN, so convey must emit CRLF or
    # its multi-line output staircases; a bare LF here would be the bug.
    Assert-Equal $true ($out.Contains("one of these keys.`r`n  q   quit`r`n")) 'ctrl-a ? uses CRLF line breaks'
    Assert-Equal $false ($out.Contains("q   quit`n") -and -not $out.Contains("q   quit`r`n")) 'ctrl-a ? does not emit bare LF'
    Remove-Item $inFile, $outFile -ErrorAction SilentlyContinue
}

function Test-CtrlCClean {
    # Ctrl+Break in a non-interactive session exits convey cleanly (exit code 0)
    $port = Get-FreePort
    $errFile = [System.IO.Path]::GetTempFileName()
    $code = [Convey.Ctrl]::RunBreakExit($Convey, "tcp-listen:$port --no-xterm", $errFile, 700, 4000)
    Assert-Equal 0 $code 'ctrl+break exits convey cleanly'
    Remove-Item $errFile -ErrorAction SilentlyContinue
}

function Test-LineEndings {
    # --crlf sends a lone LF as CRLF; --lf sends CRLF as LF
    $port = Get-FreePort
    $inFile = [System.IO.Path]::GetTempFileName()
    [System.IO.File]::WriteAllBytes($inFile, [byte[]](0x78, 0x0A))
    $p = Start-Process -FilePath $Convey `
        -ArgumentList "tcp-listen:$port", "--no-xterm", "--crlf" `
        -RedirectStandardInput $inFile -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        $got = Read-Text $client.GetStream() 8 2000
        $client.Close()
    } finally {
        Stop-Proc $p
    }
    Assert-Equal "x`r`n" $got '--crlf sends a lone LF as CRLF'

    $port = Get-FreePort
    [System.IO.File]::WriteAllBytes($inFile, [byte[]](0x79, 0x0D, 0x0A))
    $p = Start-Process -FilePath $Convey `
        -ArgumentList "tcp-listen:$port", "--no-xterm", "--lf" `
        -RedirectStandardInput $inFile -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        $got = Read-Text $client.GetStream() 8 2000
        $client.Close()
    } finally {
        Stop-Proc $p
    }
    Assert-Equal "y`n" $got '--lf sends CRLF as LF'
    Remove-Item $inFile -ErrorAction SilentlyContinue
}
#endregion

#region Logging
function Test-LogRecv {
    # --log-recv tees everything received from the target into a file.
    $port = Get-FreePort
    $payload = "log-" + ([guid]::NewGuid().ToString('N').Substring(0, 8))
    $inFile = [System.IO.Path]::GetTempFileName()
    $logFile = [System.IO.Path]::GetTempFileName()
    $outFile = [System.IO.Path]::GetTempFileName()

    $p = Start-Process -FilePath $Convey `
        -ArgumentList "tcp-listen:$port", "--no-xterm", "--log-recv", $logFile `
        -RedirectStandardInput $inFile -RedirectStandardOutput $outFile -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        $s = $client.GetStream()
        $b = [System.Text.Encoding]::ASCII.GetBytes($payload)
        $s.Write($b, 0, $b.Length); $s.Flush()
        Start-Sleep -Milliseconds 600
        $client.Close()
    } finally {
        Stop-Proc $p
    }
    Start-Sleep -Milliseconds 200
    Assert-Equal $payload ([System.IO.File]::ReadAllText($logFile).Trim()) '--log-recv: received bytes written to log file'
    Remove-Item $inFile, $logFile, $outFile -ErrorAction SilentlyContinue
}

function Test-ToggleLogging {
    # ctrl-a l turns logging off, so bytes received afterwards are not logged
    $port = Get-FreePort
    $inFile = [System.IO.Path]::GetTempFileName()
    [System.IO.File]::WriteAllBytes($inFile, [byte[]](1, 0x6c))
    $logFile = [System.IO.Path]::GetTempFileName()
    $outFile = [System.IO.Path]::GetTempFileName()

    $p = Start-Process -FilePath $Convey `
        -ArgumentList "tcp-listen:$port", "--no-xterm", "--log-recv", $logFile `
        -RedirectStandardInput $inFile -RedirectStandardOutput $outFile -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        Start-Sleep -Milliseconds 500
        $s = $client.GetStream()
        $b = [System.Text.Encoding]::ASCII.GetBytes("secret")
        $s.Write($b, 0, $b.Length); $s.Flush()
        Start-Sleep -Milliseconds 500
        $client.Close()
    } finally {
        Stop-Proc $p
    }
    Start-Sleep -Milliseconds 200
    Assert-Equal '' ([System.IO.File]::ReadAllText($logFile)) 'ctrl-a l off suppresses the log'
    Remove-Item $inFile, $logFile, $outFile -ErrorAction SilentlyContinue
}

function Test-AutoLog {
    # ctrl-a l with no configured log starts an auto-named session log
    $port = Get-FreePort
    $dir = Join-Path ([System.IO.Path]::GetTempPath()) ("convey-auto-" + [guid]::NewGuid().ToString('N').Substring(0, 8))
    New-Item -ItemType Directory -Path $dir | Out-Null
    $inFile = [System.IO.Path]::GetTempFileName()
    [System.IO.File]::WriteAllBytes($inFile, [byte[]](1, 0x6c))
    $outFile = [System.IO.Path]::GetTempFileName()

    $p = Start-Process -FilePath $Convey `
        -ArgumentList "tcp-listen:$port", "--no-xterm" `
        -RedirectStandardInput $inFile -RedirectStandardOutput $outFile -WorkingDirectory $dir -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        Start-Sleep -Milliseconds 500
        $s = $client.GetStream()
        $b = [System.Text.Encoding]::ASCII.GetBytes("autocap")
        $s.Write($b, 0, $b.Length); $s.Flush()
        Start-Sleep -Milliseconds 500
        $client.Close()
    } finally {
        Stop-Proc $p
    }
    Start-Sleep -Milliseconds 200
    $logs = @(Get-ChildItem -Path $dir -Filter 'convey-*.log')
    Assert-Equal 1 $logs.Count 'ctrl-a l creates one auto-named log'
    if ($logs.Count -ge 1) {
        Assert-Equal $true ([System.IO.File]::ReadAllText($logs[0].FullName).Contains('autocap')) 'auto log captures received bytes'
    }
    Remove-Item $inFile, $outFile -ErrorAction SilentlyContinue
    Remove-Item $dir -Recurse -Force -ErrorAction SilentlyContinue
}

function Test-LogSend {
    # --log-send tees everything sent to the target into a file.
    $port = Get-FreePort
    $payload = "send-" + ([guid]::NewGuid().ToString('N').Substring(0, 8))
    $inFile = [System.IO.Path]::GetTempFileName()
    $outFile = [System.IO.Path]::GetTempFileName()
    $sendLog = [System.IO.Path]::GetTempFileName()
    [System.IO.File]::WriteAllText($inFile, $payload)

    $p = Start-Process -FilePath $Convey `
        -ArgumentList "tcp-listen:$port", "--no-xterm", "--log-send", $sendLog `
        -RedirectStandardInput $inFile -RedirectStandardOutput $outFile -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        $s = $client.GetStream()
        Read-Text $s 256 3000 | Out-Null
        Start-Sleep -Milliseconds 400
        $client.Close()
    } finally {
        Stop-Proc $p
    }
    Start-Sleep -Milliseconds 200
    Assert-Equal $payload ([System.IO.File]::ReadAllText($sendLog).Trim()) '--log-send: sent bytes written to log file'
    Remove-Item $inFile, $outFile, $sendLog -ErrorAction SilentlyContinue
}

function Test-LogConflict {
    # Two log options must not name the same file.
    $port = Get-FreePort
    $same = [System.IO.Path]::GetTempFileName()
    $errFile = [System.IO.Path]::GetTempFileName()

    $p = Start-Process -FilePath $Convey `
        -ArgumentList "tcp-listen:$port", "--no-xterm", "--log", $same, "--log-recv", $same `
        -RedirectStandardError $errFile -PassThru -NoNewWindow -Wait
    $err = [System.IO.File]::ReadAllText($errFile)
    Assert-Equal $true ($p.ExitCode -ne 0) '--log conflict: exits with error'
    Assert-Equal $true ($err.Contains('different file')) '--log conflict: reports the clash'
    Remove-Item $same, $errFile -ErrorAction SilentlyContinue
}

function Test-Log {
    # --log marks each block > (sent) or < (received) in one file.
    $port = Get-FreePort
    $sent = "tx-" + ([guid]::NewGuid().ToString('N').Substring(0, 8))
    $recv = "rx-" + ([guid]::NewGuid().ToString('N').Substring(0, 8))
    $inFile = [System.IO.Path]::GetTempFileName()
    $outFile = [System.IO.Path]::GetTempFileName()
    $bothLog = [System.IO.Path]::GetTempFileName()
    [System.IO.File]::WriteAllText($inFile, $sent)

    $p = Start-Process -FilePath $Convey `
        -ArgumentList "tcp-listen:$port", "--no-xterm", "--log", $bothLog `
        -RedirectStandardInput $inFile -RedirectStandardOutput $outFile -PassThru -NoNewWindow
    try {
        Start-Sleep -Milliseconds 600
        $client = [System.Net.Sockets.TcpClient]::new()
        $client.Connect('127.0.0.1', $port)
        $s = $client.GetStream()
        Read-Text $s 256 3000 | Out-Null
        $b = [System.Text.Encoding]::ASCII.GetBytes($recv)
        $s.Write($b, 0, $b.Length); $s.Flush()
        Start-Sleep -Milliseconds 500
        $client.Close()
    } finally {
        Stop-Proc $p
    }
    Start-Sleep -Milliseconds 200
    $log = [System.IO.File]::ReadAllText($bothLog)
    Assert-Equal $true $log.Contains("> $sent") '--log: sent block marked with >'
    Assert-Equal $true $log.Contains("< $recv") '--log: received block marked with <'
    Remove-Item $inFile, $outFile, $bothLog -ErrorAction SilentlyContinue
}
#endregion

#region Runner
$tests = @(
    'Test-HelpCommands'
    'Test-ListPorts'
    'Test-SendFile'
    'Test-SendFileReconnect'
    'Test-SendInit'
    'Test-Expect'
    'Test-ExpectTimeout'
    'Test-ExpectReply'
    'Test-TcpListenRoundTrip'
    'Test-TcpListenIPv6'
    'Test-UnixRoundTrip'
    'Test-Bridge'
    'Test-Relay'
    'Test-RelayPipe'
    'Test-TcpClientReconnect'
    'Test-ReconnectStatus'
    'Test-ConsoleReconnect'
    'Test-ReadOnly'
    'Test-LocalEcho'
    'Test-Timestamps'
    'Test-TimestampsIso8601'
    'Test-TimestampsCustom'
    'Test-TimestampsElapsed'
    'Test-TimestampsToggle'
    'Test-Hex'
    'Test-CtrlAQuit'
    'Test-CustomEscape'
    'Test-CtrlABreak'
    'Test-CtrlAModem'
    'Test-CtrlAUnknownCommand'
    'Test-CtrlAMenu'
    'Test-CtrlCClean'
    'Test-LineEndings'
    'Test-LogRecv'
    'Test-ToggleLogging'
    'Test-AutoLog'
    'Test-LogSend'
    'Test-LogConflict'
    'Test-Log'
)

Write-Host "Testing $Convey"
$tests = @($tests -like $Filter)
if (!$tests.Count) { throw "No integration tests matched '$Filter'." }
foreach ($t in $tests) { & $t }

if ($script:failures -gt 0) {
    Write-Host "$($script:failures) test(s) failed."
    exit 1
}
Write-Host "All tests passed."
exit 0
#endregion
