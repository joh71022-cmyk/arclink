# Test tooling: prints how loud the sound going INTO a playback device is (default: VB-CABLE's "CABLE Input"),
# sampled for a few seconds. 0 = silence. Used to prove the headset microphone reaches the virtual microphone.
param([string]$Match = 'CABLE Input', [int]$Seconds = 6)
Add-Type @"
using System; using System.Runtime.InteropServices;
[ComImport, Guid("BCDE0395-E52F-467C-8E3D-C4579291692E")] class MMDeviceEnumerator {}
[Guid("A95664D2-9614-4F35-A746-DE8DB63617E6"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)] interface IMMDeviceEnumerator {
  int EnumAudioEndpoints(int flow, int mask, out IMMDeviceCollection c); }
[Guid("0BD7A1BE-7A1A-44DB-8397-CC5392387B5E"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)] interface IMMDeviceCollection {
  int GetCount(out int n); int Item(int i, out IMMDevice d); }
[Guid("D666063F-1587-4E43-81F1-B948E807363F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)] interface IMMDevice {
  int Activate(ref Guid iid, int ctx, IntPtr p, [MarshalAs(UnmanagedType.IUnknown)] out object o);
  int OpenPropertyStore(int access, out IPropertyStore s); }
[Guid("886d8eeb-8cf2-4446-8d02-cdba1dbdcf99"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)] interface IPropertyStore {
  int GetCount(out int n); int GetAt(int i, out PKEY k); int GetValue(ref PKEY k, out PROPVARIANT v); }
[Guid("C02216F6-8C67-4B5B-9D00-D008E73E0064"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)] interface IAudioMeterInformation { int GetPeakValue(out float p); }
[StructLayout(LayoutKind.Sequential)] public struct PKEY { public Guid g; public int id; }
[StructLayout(LayoutKind.Explicit)] public struct PROPVARIANT { [FieldOffset(0)] public short vt; [FieldOffset(8)] public IntPtr p; }
public static class Meter {
  public static string Run(string match, int secs) {
    var e = (IMMDeviceEnumerator)new MMDeviceEnumerator(); IMMDeviceCollection c; e.EnumAudioEndpoints(0, 1, out c); int n; c.GetCount(out n);
    for (int i = 0; i < n; i++) { IMMDevice d; c.Item(i, out d); IPropertyStore s; d.OpenPropertyStore(0, out s);
      var k = new PKEY { g = new Guid("a45c254e-df1c-4efd-8020-67d146a850e0"), id = 14 }; PROPVARIANT v; s.GetValue(ref k, out v);
      string name = Marshal.PtrToStringUni(v.p) ?? "";
      if (name.IndexOf(match, StringComparison.OrdinalIgnoreCase) < 0) continue;
      var iid = new Guid("C02216F6-8C67-4B5B-9D00-D008E73E0064"); object o; d.Activate(ref iid, 23, IntPtr.Zero, out o); var m = (IAudioMeterInformation)o;
      float max = 0; int hits = 0; for (int t = 0; t < secs * 20; t++) { float p; m.GetPeakValue(out p); if (p > max) max = p; if (p > 0.01f) hits++; System.Threading.Thread.Sleep(50); }
      return name + ": peak " + max.ToString("0.000") + ", sound heard in " + hits + " of " + secs * 20 + " checks"; }
    return "no playback device matching '" + match + "'"; } }
"@
[Meter]::Run($Match, $Seconds)
