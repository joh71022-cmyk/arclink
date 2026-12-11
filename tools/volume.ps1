# Test tooling: prints the Windows master volume (0-100). Used to check the headset's Vol +/- keys reach the PC.
Add-Type @"
using System; using System.Runtime.InteropServices;
[ComImport, Guid("BCDE0395-E52F-467C-8E3D-C4579291692E")] class MMDE3 {}
[Guid("A95664D2-9614-4F35-A746-DE8DB63617E6"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)] interface IEnum3 { int EnumAudioEndpoints(int f, int m, out IntPtr c); int GetDefaultAudioEndpoint(int flow, int role, out IDev3 d); }
[Guid("D666063F-1587-4E43-81F1-B948E807363F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)] interface IDev3 { int Activate(ref Guid iid, int ctx, IntPtr p, [MarshalAs(UnmanagedType.IUnknown)] out object o); }
[Guid("5CDF2C82-841E-4546-9722-0CF74078229A"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)] interface IVol3 {
  int a(IntPtr p); int b(IntPtr p); int c(out uint n); int d(float v, Guid g); int e(float v, Guid g); int f(out float v); int GetMasterVolumeLevelScalar(out float v); }
public static class Vol { public static int Get() { var e = (IEnum3)new MMDE3(); IDev3 d; e.GetDefaultAudioEndpoint(0, 1, out d); var iid = new Guid("5CDF2C82-841E-4546-9722-0CF74078229A"); object o; d.Activate(ref iid, 23, IntPtr.Zero, out o); float v; ((IVol3)o).GetMasterVolumeLevelScalar(out v); return (int)Math.Round(v * 100); } }
"@
[Vol]::Get()
