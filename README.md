# gf6600gt-emu
This wrapper for old x86 dx9 games emulates performance of my childhood PC: GeForce 6600GT (256 MB RAM version) + Athlon 64 3000+. AI generated just for fun.

## How to build:
1) Download VS build tools
2) run x86 Native Tools Command Prompt from project's folder
3) compile with:
```cl /O2 /EHsc /LD /MT d3d9.cpp hw_spoof.cpp /link /EXPORT:Direct3DCreate9 /EXPORT:Direct3DShaderValidatorCreate9 /EXPORT:D3DPERF_BeginEvent /EXPORT:D3DPERF_EndEvent /EXPORT:D3DPERF_GetStatus /EXPORT:D3DPERF_QueryRepeatFrame /EXPORT:D3DPERF_SetMarker /EXPORT:D3DPERF_SetOptions /EXPORT:D3DPERF_SetRegion /EXPORT:DebugSetLevel /EXPORT:DebugSetMute /OUT:d3d9.dll```

4) (optional) compile validator:
```cl /O2 /EHsc /MT hw_check.cpp /Fe:hw_check.exe```

5) (optional) run "hw_check.exe" and if all goes right, you'll see:

```============================================================
   2005 HARDWARE EMULATION VALIDATOR (d3d9.dll wrapper)
============================================================

[GPU] Видеокарта:  NVIDIA GeForce 6600 GT
[GPU] Драйвер:     nv4_disp.dll (v6.10.14.7772)
[GPU] Vendor/Dev:  0x10DE / 0x0140 (Rev: 0xA2)
[GPU] Свободно VRAM: 256 MB

[CPU] Модель (Реестр): AMD Athlon(tm) 64 Processor 3000+
[CPU] Частота (~MHz):  1800 MHz
[CPU] Ядра (SysInfo):  1 (Маска: 0x1)
[CPU] Ядра (Native):   1

[PHYSX] Загрузка PhysXDevice.dll: [OK] ЗАБЛОКИРОВАНО (Физика принудительно на CPU)
[SYS]   Process Affinity Mask:   0x1 (1 = привязан к 1 ядру)
============================================================
Press any key to continue . . .
```

## How to use:
Drag & drop "d3d9.dll" to game's folder near .exe-file and launch game.

And you will see (via monitoring software like MSI Afterburner) the FPS that this game would deliver on a similar PC; you will also see 100% load on a single thread (that’s normal :D).

This wrapper was calibrated using 3DMark05 tests and verified in the following games:
- Half-Life 2 (Steam-legacy branch)
- TR: Underworld
- Far Cry 1
- Sledgehammer/Gear Grinder
