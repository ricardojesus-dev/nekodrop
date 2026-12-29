# SPDX-License-Identifier: GPL-2.0-only
<#
Gives an RTL8192CU USB adapter to nekodrop's radio, or back to Windows.

With no switch it binds the adapter to WinUSB, the driver Windows itself ships
for programs that drive a USB device on their own. Nothing is installed or
signed: it is what Device Manager does under "Let me pick from a list".
-Restore lets Windows choose its Wi-Fi driver again.

Only the adapter with the given hardware ID is touched. Needs administrator
rights. Everything done goes to -Log as well.
#>
param(
  [switch]$Restore,
  [string]$HardwareId = 'USB\VID_0BDA&PID_8178',
  [string]$Log
)
$ErrorActionPreference = 'Stop'
$interfaceGuid = '{F1524FB8-F010-49B1-908D-EAAEF1A5261C}'

function Write-Step([string]$text) {
  Write-Host $text
  if ($Log) { Add-Content -LiteralPath $Log -Value ("{0:HH:mm:ss} {1}" -f (Get-Date), $text) -Encoding UTF8 }
}

Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;

public static class UsbDriver {
  [StructLayout(LayoutKind.Sequential)]
  struct DevInfo { public int Size; public Guid Class; public uint Inst; public IntPtr Reserved; }

  [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
  struct InstallParams {
    public int Size; public uint Flags, FlagsEx; public IntPtr Parent, Handler, Context, Queue, Reserved;
    public uint Reserved2;
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 260)] public string DriverPath;
  }

  [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
  struct DriverInfo {
    public int Size; public uint Type; public IntPtr Reserved;
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string Description;
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string Manufacturer;
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string Provider;
    public uint DateLow, DateHigh; public ulong Version;
  }

  const string Setup = "setupapi.dll";
  [DllImport(Setup, SetLastError = true)] static extern IntPtr SetupDiCreateDeviceInfoList(IntPtr cls, IntPtr hwnd);
  [DllImport(Setup, SetLastError = true)] static extern bool SetupDiDestroyDeviceInfoList(IntPtr set);
  [DllImport(Setup, SetLastError = true, CharSet = CharSet.Unicode)]
  static extern bool SetupDiOpenDeviceInfoW(IntPtr set, string id, IntPtr hwnd, uint flags, ref DevInfo info);
  [DllImport(Setup, SetLastError = true, CharSet = CharSet.Unicode)]
  static extern bool SetupDiGetDeviceInstallParamsW(IntPtr set, ref DevInfo info, ref InstallParams p);
  [DllImport(Setup, SetLastError = true, CharSet = CharSet.Unicode)]
  static extern bool SetupDiSetDeviceInstallParamsW(IntPtr set, ref DevInfo info, ref InstallParams p);
  [DllImport(Setup, SetLastError = true)]
  static extern bool SetupDiBuildDriverInfoList(IntPtr set, ref DevInfo info, uint type);
  [DllImport(Setup, SetLastError = true)]
  static extern bool SetupDiDestroyDriverInfoList(IntPtr set, ref DevInfo info, uint type);
  [DllImport(Setup, SetLastError = true, CharSet = CharSet.Unicode)]
  static extern bool SetupDiEnumDriverInfoW(IntPtr set, ref DevInfo info, uint type, uint index, ref DriverInfo d);
  [DllImport(Setup, SetLastError = true, CharSet = CharSet.Unicode)]
  static extern bool SetupDiGetDriverInfoDetailW(IntPtr set, ref DevInfo info, ref DriverInfo d, IntPtr detail, int size, out int needed);
  [DllImport(Setup, SetLastError = true, CharSet = CharSet.Unicode)]
  static extern bool SetupDiSetDeviceRegistryPropertyW(IntPtr set, ref DevInfo info, uint property, byte[] data, int size);
  [DllImport("newdev.dll", SetLastError = true)]
  static extern bool DiInstallDevice(IntPtr hwnd, IntPtr set, ref DevInfo info, ref DriverInfo d, uint flags, out bool reboot);
  [DllImport("newdev.dll", SetLastError = true, EntryPoint = "DiInstallDevice")]
  static extern bool DiInstallBest(IntPtr hwnd, IntPtr set, ref DevInfo info, IntPtr none, uint flags, out bool reboot);

  const uint ClassDrivers = 1, ClassGuidProperty = 8;
  const uint QuietInstall = 0x00800000, EnumSingleInf = 0x00010000, AllowExcluded = 0x00000800;
  static readonly Guid UsbDeviceClass = new Guid("88BAE032-5A81-49f0-BC3D-A4FF138216D6");

  static void Check(bool ok, string what) {
    if (!ok) { int e = Marshal.GetLastWin32Error(); throw new Win32Exception(e, what + ": " + new Win32Exception(e).Message + " (0x" + e.ToString("x") + ")"); }
  }

  static IntPtr Open(string id, out DevInfo info) {
    IntPtr set = SetupDiCreateDeviceInfoList(IntPtr.Zero, IntPtr.Zero);
    Check(set != new IntPtr(-1), "device list");
    info = new DevInfo(); info.Size = Marshal.SizeOf(typeof(DevInfo));
    Check(SetupDiOpenDeviceInfoW(set, id, IntPtr.Zero, 0, ref info), "open device");
    return set;
  }

  static void SetClass(IntPtr set, ref DevInfo info, Guid cls) {
    byte[] text = Encoding.Unicode.GetBytes(cls.ToString("B") + "\0");
    Check(SetupDiSetDeviceRegistryPropertyW(set, ref info, ClassGuidProperty, text, text.Length), "set class");
  }

  /* The hardware ID the driver entry names. */
  static string IdOf(IntPtr set, ref DevInfo info, ref DriverInfo d) {
    const int size = 8192, fixedSize = 1584, idAt = 1576;
    IntPtr detail = Marshal.AllocHGlobal(size);
    try {
      for (int i = 0; i < size; i += 4) Marshal.WriteInt32(detail, i, 0);
      Marshal.WriteInt32(detail, fixedSize);
      int needed;
      if (!SetupDiGetDriverInfoDetailW(set, ref info, ref d, detail, size, out needed)) return "";
      return Marshal.PtrToStringUni(IntPtr.Add(detail, idAt)) ?? "";
    } finally { Marshal.FreeHGlobal(detail); }
  }

  public static string UseWinUsb(string id, string inf) {
    if (IntPtr.Size != 8) throw new InvalidOperationException("run this in 64-bit PowerShell");
    DevInfo info; IntPtr set = Open(id, out info);
    Guid before = info.Class; bool changed = false, done = false;
    try {
      /* Class drivers are looked up in the device's own class. */
      SetClass(set, ref info, UsbDeviceClass); changed = true;
      SetupDiDestroyDeviceInfoList(set);
      set = Open(id, out info);
      InstallParams p = new InstallParams(); p.Size = Marshal.SizeOf(typeof(InstallParams));
      Check(SetupDiGetDeviceInstallParamsW(set, ref info, ref p), "read install parameters");
      p.Flags |= QuietInstall | EnumSingleInf; p.FlagsEx |= AllowExcluded; p.DriverPath = inf;
      Check(SetupDiSetDeviceInstallParamsW(set, ref info, ref p), "set install parameters");
      Check(SetupDiBuildDriverInfoList(set, ref info, ClassDrivers), "list drivers");
      DriverInfo d = new DriverInfo(); string seen = "";
      for (uint i = 0; ; i++) {
        d = new DriverInfo(); d.Size = Marshal.SizeOf(typeof(DriverInfo));
        if (!SetupDiEnumDriverInfoW(set, ref info, ClassDrivers, i, ref d))
          throw new InvalidOperationException("winusb.inf has no entry for a generic device; it has:" + seen);
        string hw = IdOf(set, ref info, ref d);
        seen += " [" + d.Description + " | " + hw + "]";
        if (string.Equals(hw, "USB\\MS_COMP_WINUSB", StringComparison.OrdinalIgnoreCase)) break;
      }
      bool reboot;
      Check(DiInstallDevice(IntPtr.Zero, set, ref info, ref d, 0, out reboot), "install " + d.Description);
      done = true;
      return d.Description + " by " + d.Provider + (reboot ? "; Windows asks for a restart" : "");
    } finally {
      if (changed && !done) { try { SetClass(set, ref info, before); } catch (Exception) { } }
      SetupDiDestroyDeviceInfoList(set);
    }
  }

  public static string UseBest(string id) {
    DevInfo info; IntPtr set = Open(id, out info);
    try {
      bool reboot;
      Check(DiInstallBest(IntPtr.Zero, set, ref info, IntPtr.Zero, 0, out reboot), "install the best driver");
      return reboot ? "Windows asks for a restart" : "done";
    } finally { SetupDiDestroyDeviceInfoList(set); }
  }
}
'@

function Get-Adapter {
  @(Get-PnpDevice -PresentOnly -InstanceId "$HardwareId\*" -ErrorAction SilentlyContinue)
}
function Get-Service-Of($device) {
  (Get-PnpDeviceProperty -InstanceId $device.InstanceId -KeyName 'DEVPKEY_Device_Service' -ErrorAction SilentlyContinue).Data
}

try {
  $found = @(Get-Adapter)
  if ($found.Count -ne 1) { throw "found $($found.Count) adapters with $HardwareId, expected one" }
  $id = $found[0].InstanceId
  Write-Step "$id is on $(Get-Service-Of $found[0]) ($($found[0].FriendlyName))"
  if ($Restore) {
    Write-Step ("back to Windows: " + [UsbDriver]::UseBest($id))
  } else {
    if ((Get-Service-Of $found[0]) -ne 'WINUSB') {
      Write-Step ("installed " + [UsbDriver]::UseWinUsb($id, "$env:windir\INF\winusb.inf"))
    }
    $key = "HKLM:\SYSTEM\CurrentControlSet\Enum\$id\Device Parameters"
    New-ItemProperty -LiteralPath $key -Name DeviceInterfaceGUIDs -PropertyType MultiString -Value @($interfaceGuid) -Force | Out-Null
    $restart = & "$env:windir\System32\pnputil.exe" /restart-device $id 2>&1
    Write-Step ("restarted: " + (($restart | Where-Object { "$_".Trim() }) -join ' / '))
  }
  Start-Sleep -Seconds 2
  $now = @(Get-Adapter)
  Write-Step "now on $(Get-Service-Of $now[0]), class $($now[0].Class), status $($now[0].Status)"
  $ok = ((Get-Service-Of $now[0]) -eq 'WINUSB') -ne [bool]$Restore
  Write-Step $(if ($ok) { 'OK' } else { 'FAILED' })
  exit $(if ($ok) { 0 } else { 1 })
} catch {
  Write-Step "FAILED: $($_.Exception.Message)"
  exit 1
}
