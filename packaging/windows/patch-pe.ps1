param(
    [Parameter(Mandatory = $true)][string]$ExePath,
    [Parameter(Mandatory = $true)][string]$IconPath,
    [Parameter(Mandatory = $true)][string]$ManifestPath
)

$ErrorActionPreference = "Stop"
$exeFull = (Resolve-Path $ExePath).Path
$icoFull = (Resolve-Path $IconPath).Path
$manFull = (Resolve-Path $ManifestPath).Path

Add-Type -TypeDefinition @"
using System;
using System.IO;
using System.Runtime.InteropServices;

public static class PePatcher {
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern IntPtr BeginUpdateResourceW(string pFileName, bool bDeleteExistingResources);

    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool UpdateResourceW(IntPtr hUpdate, IntPtr lpType, IntPtr lpName, ushort wLanguage, byte[] lpData, uint cbData);

    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool EndUpdateResourceW(IntPtr hUpdate, bool fDiscard);

    public static void EmbedResources(string exePath, string icoPath, string manifestPath) {
        IntPtr h = BeginUpdateResourceW(exePath, false);
        if (h == IntPtr.Zero) throw new Exception("BeginUpdateResourceW failed: " + Marshal.GetLastWin32Error());
        bool ok = false;
        try {
            // 1. Embed Per-Monitor V2 DPI Manifest (RT_MANIFEST = 24, ID = 1)
            byte[] manBytes = File.ReadAllBytes(manifestPath);
            if (!UpdateResourceW(h, (IntPtr)24, (IntPtr)1, 1033, manBytes, (uint)manBytes.Length)) {
                throw new Exception("UpdateResourceW(RT_MANIFEST) failed: " + Marshal.GetLastWin32Error());
            }

            // 2. Embed multi-size ICO (RT_ICON = 3, RT_GROUP_ICON = 14, ID = 1)
            byte[] ico = File.ReadAllBytes(icoPath);
            ushort count = BitConverter.ToUInt16(ico, 4);
            using (MemoryStream grp = new MemoryStream())
            using (BinaryWriter bw = new BinaryWriter(grp)) {
                bw.Write((ushort)0);
                bw.Write((ushort)1);
                bw.Write(count);
                for (ushort i = 0; i < count; i++) {
                    int off = 6 + i * 16;
                    byte w = ico[off + 0];
                    byte ht = ico[off + 1];
                    byte cc = ico[off + 2];
                    byte res = ico[off + 3];
                    ushort planes = BitConverter.ToUInt16(ico, off + 4);
                    ushort bpp = BitConverter.ToUInt16(ico, off + 6);
                    uint sz = BitConverter.ToUInt32(ico, off + 8);
                    uint imgOff = BitConverter.ToUInt32(ico, off + 12);

                    byte[] img = new byte[sz];
                    Buffer.BlockCopy(ico, (int)imgOff, img, 0, (int)sz);
                    ushort iconId = (ushort)(i + 1);
                    if (!UpdateResourceW(h, (IntPtr)3, (IntPtr)iconId, 1033, img, sz)) {
                        throw new Exception("UpdateResourceW(RT_ICON) failed: " + Marshal.GetLastWin32Error());
                    }

                    bw.Write(w);
                    bw.Write(ht);
                    bw.Write(cc);
                    bw.Write(res);
                    bw.Write(planes);
                    bw.Write(bpp);
                    bw.Write(sz);
                    bw.Write(iconId);
                }
                byte[] grpBytes = grp.ToArray();
                if (!UpdateResourceW(h, (IntPtr)14, (IntPtr)1, 1033, grpBytes, (uint)grpBytes.Length)) {
                    throw new Exception("UpdateResourceW(RT_GROUP_ICON) failed: " + Marshal.GetLastWin32Error());
                }
            }
            ok = true;
        } finally {
            if (!EndUpdateResourceW(h, !ok) && ok) {
                throw new Exception("EndUpdateResourceW failed: " + Marshal.GetLastWin32Error());
            }
        }
    }

    public static void SetGuiSubsystem(string exePath) {
        using (FileStream fs = new FileStream(exePath, FileMode.Open, FileAccess.ReadWrite, FileShare.None))
        using (BinaryReader br = new BinaryReader(fs))
        using (BinaryWriter bw = new BinaryWriter(fs)) {
            fs.Seek(0x3C, SeekOrigin.Begin);
            int peOff = br.ReadInt32();
            fs.Seek(peOff, SeekOrigin.Begin);
            uint sig = br.ReadUInt32();
            if (sig != 0x00004550) throw new Exception("Not a PE file");
            // Optional header begins at peOff + 24; Subsystem field is at +68 inside Optional Header (PE32 and PE32+).
            long subOff = peOff + 24 + 68;
            fs.Seek(subOff, SeekOrigin.Begin);
            ushort cur = br.ReadUInt16();
            if (cur != 2) {
                fs.Seek(subOff, SeekOrigin.Begin);
                bw.Write((ushort)2); // IMAGE_SUBSYSTEM_WINDOWS_GUI
            }
        }
    }
}
"@

Write-Host "==> Embedding Per-Monitor V2 DPI manifest & app icon into $exeFull ..."
[PePatcher]::EmbedResources($exeFull, $icoFull, $manFull)
Write-Host "==> Switching PE subsystem to WINDOWS_GUI (no console window) ..."
[PePatcher]::SetGuiSubsystem($exeFull)
Write-Host "==> PE patching complete."
