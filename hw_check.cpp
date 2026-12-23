#include <windows.h>
#include <d3d9.h>
#include <cstdio>
#include <iostream>

#pragma comment(lib, "d3d9.lib")
#pragma comment(lib, "advapi32.lib")

int main() {
    SetConsoleOutputCP(CP_UTF8);
    printf("============================================================\n");
    printf("   2005 HARDWARE EMULATION VALIDATOR (d3d9.dll wrapper)     \n");
    printf("============================================================\n\n");

    // 1. Инициализируем Direct3D9 (это активирует SafeInit() и InitHardwareSpoof() внутри вашей d3d9.dll)
    IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d) {
        printf("[ERROR] Не удалось вызвать Direct3DCreate9! Проверьте наличие d3d9.dll рядом.\n");
        system("pause");
        return 1;
    }

    // 2. Проверяем видеокарту через GetAdapterIdentifier
    D3DADAPTER_IDENTIFIER9 adapterId = {};
    if (SUCCEEDED(d3d->GetAdapterIdentifier(D3DADAPTER_DEFAULT, 0, &adapterId))) {
        printf("[GPU] Видеокарта:  %s\n", adapterId.Description);
        printf("[GPU] Драйвер:     %s (v%u.%u.%u.%u)\n",
            adapterId.Driver,
            HIWORD(adapterId.DriverVersion.HighPart),
            LOWORD(adapterId.DriverVersion.HighPart),
            HIWORD(adapterId.DriverVersion.LowPart),
            LOWORD(adapterId.DriverVersion.LowPart));
        printf("[GPU] Vendor/Dev:  0x%04X / 0x%04X (Rev: 0x%02X)\n",
            adapterId.VendorId, adapterId.DeviceId, adapterId.Revision);
    }

    // Проверяем VRAM через временное устройство D3D9
    HWND hWnd = GetConsoleWindow();
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = hWnd;

    IDirect3DDevice9* dev = nullptr;
    if (SUCCEEDED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hWnd,
        D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev)) && dev) {
        UINT vramMB = dev->GetAvailableTextureMem() / (1024 * 1024);
        printf("[GPU] Свободно VRAM: %u MB\n\n", vramMB);
        dev->Release();
    } else {
        printf("[GPU] Не удалось создать тестовый девайс для замера VRAM.\n\n");
    }

    // 3. Проверяем подмену CPU в реестре (через перехваченный RegQueryValueExA)
    HKEY hKey = nullptr;
    char cpuName[256] = "Не прочитано";
    DWORD cpuMhz = 0;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        DWORD szName = sizeof(cpuName);
        RegQueryValueExA(hKey, "ProcessorNameString", nullptr, nullptr, reinterpret_cast<LPBYTE>(cpuName), &szName);

        DWORD szMhz = sizeof(cpuMhz);
        RegQueryValueExA(hKey, "~MHz", nullptr, nullptr, reinterpret_cast<LPBYTE>(&cpuMhz), &szMhz);
        RegCloseKey(hKey);
    }

    // 4. Проверяем количество ядер через GetSystemInfo и GetNativeSystemInfo
    SYSTEM_INFO sysInfo = {};
    GetSystemInfo(&sysInfo);

    SYSTEM_INFO nativeInfo = {};
    GetNativeSystemInfo(&nativeInfo);

    printf("[CPU] Модель (Реестр): %s\n", cpuName);
    printf("[CPU] Частота (~MHz):  %u MHz\n", cpuMhz);
    printf("[CPU] Ядра (SysInfo):  %u (Маска: 0x%X)\n", sysInfo.dwNumberOfProcessors, (UINT)sysInfo.dwActiveProcessorMask);
    printf("[CPU] Ядра (Native):   %u\n\n", nativeInfo.dwNumberOfProcessors);

    // 5. Проверяем блокировку аппаратного PhysX (PhysXDevice.dll)
    HMODULE hPhysXDevice = LoadLibraryA("PhysXDevice.dll");
    if (!hPhysXDevice) {
        printf("[PHYSX] Загрузка PhysXDevice.dll: [OK] ЗАБЛОКИРОВАНО (Физика принудительно на CPU)\n");
    } else {
        printf("[PHYSX] Загрузка PhysXDevice.dll: [WARN] Загружена! (GPU PhysX не заблокирован)\n");
        FreeLibrary(hPhysXDevice);
    }

    // 6. Проверяем привязку процесса к 1 ядру (Affinity)
    DWORD_PTR procMask = 0, sysMask = 0;
    GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask);
    printf("[SYS]   Process Affinity Mask:   0x%X (1 = привязан к 1 ядру)\n", (UINT)procMask);

    printf("\n============================================================\n");
    d3d->Release();
    system("pause");
    return 0;
}
