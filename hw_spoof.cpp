#include "hw_spoof.h"
#include <windows.h>
#include <cstring>
#include <cwchar>
#include <cstdint>

#pragma comment(lib, "advapi32.lib")

namespace {
    // Универсальный x86-трамплин с безопасным разбором пролога стандартных WinAPI (5-7 байт)
    BYTE* g_TrampolinePool = nullptr;
    size_t g_PoolOffset = 0;

    // Минимальный декодер длины x86-инструкций для стандартных прологов WinAPI
    size_t GetInstructionLengthX86(const BYTE* code) {
        const BYTE* p = code;
        // Префиксы
        while (*p == 0x66 || *p == 0x67 || *p == 0xF0 || *p == 0xF2 || *p == 0xF3 ||
               *p == 0x2E || *p == 0x36 || *p == 0x3E || *p == 0x26 || *p == 0x64 || *p == 0x65) {
            p++;
        }
        BYTE op = *p++;
        if (op == 0x90 || (op >= 0x50 && op <= 0x5F)) return (p - code); // nop, push/pop reg
        if (op == 0x6A) return (p - code) + 1; // push imm8
        if (op == 0x68) return (p - code) + 4; // push imm32
        if (op == 0xEB) return (p - code) + 1; // jmp rel8
        if (op == 0xE9 || op == 0xE8) return (p - code) + 4; // jmp/call rel32
        if (op == 0xFF) {
            BYTE modrm = *p++;
            if ((modrm & 0xC7) == 0x05) return (p - code) + 4; // jmp/call [disp32]
            if ((modrm & 0xC0) == 0x40) return (p - code) + 1;
            if ((modrm & 0xC0) == 0x80) return (p - code) + 4;
            return (p - code);
        }
        if (op == 0x8B || op == 0x89 || op == 0x83 || op == 0x81 || op == 0x33 || op == 0x3B || op == 0x85) {
            BYTE modrm = *p++;
            BYTE mod = modrm >> 6;
            BYTE rm = modrm & 7;
            if (mod != 3 && rm == 4) p++; // SIB
            if (mod == 0 && rm == 5) p += 4;
            else if (mod == 1) p += 1;
            else if (mod == 2) p += 4;
            if (op == 0x83) p += 1;
            if (op == 0x81) p += 4;
            return (p - code);
        }
        if (op == 0xA1 || op == 0xA3) return (p - code) + 4; // mov eax, [moffs32]
        if (op >= 0xB8 && op <= 0xBF) return (p - code) + 4; // mov reg, imm32
        return 0; // Неизвестная инструкция
    }

    void* InstallInlineHook(void* targetFunc, void* detourFunc) {
        if (!targetFunc || !detourFunc) return nullptr;
        if (!g_TrampolinePool) {
            g_TrampolinePool = reinterpret_cast<BYTE*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
            if (!g_TrampolinePool) return nullptr;
        }

        BYTE* target = reinterpret_cast<BYTE*>(targetFunc);
        // Если функция начинается с безусловного перехода (jmp [iat] или jmp rel32 в kernelbase), идем по цепочке
        for (int hops = 0; hops < 4; ++hops) {
            if (target[0] == 0xFF && target[1] == 0x25) { // jmp dword ptr [addr]
                BYTE** iatEntry = *reinterpret_cast<BYTE***>(target + 2);
                if (iatEntry && *iatEntry) target = *iatEntry;
            } else if (target[0] == 0xE9) { // jmp rel32
                int32_t rel = *reinterpret_cast<int32_t*>(target + 1);
                target = target + 5 + rel;
            } else {
                break;
            }
        }

        size_t stolenBytes = 0;
        while (stolenBytes < 5) {
            size_t len = GetInstructionLengthX86(target + stolenBytes);
            if (len == 0) return nullptr; // Безопасный выход, если пролог нестандартный
            stolenBytes += len;
        }

        BYTE* trampoline = g_TrampolinePool + g_PoolOffset;
        g_PoolOffset += (stolenBytes + 16);

        memcpy(trampoline, target, stolenBytes);
        // Если первая скопированная инструкция была относительным переходом (jmp rel8/rel32), не трогаем
        if (trampoline[0] == 0xEB || trampoline[0] == 0xE9 || trampoline[0] == 0xE8) return nullptr;

        trampoline[stolenBytes] = 0xE9; // jmp back
        *reinterpret_cast<int32_t*>(trampoline + stolenBytes + 1) =
            static_cast<int32_t>((target + stolenBytes) - (trampoline + stolenBytes + 5));

        DWORD oldProtect;
        if (!VirtualProtect(target, stolenBytes, PAGE_EXECUTE_READWRITE, &oldProtect)) return nullptr;

        target[0] = 0xE9; // jmp detourFunc
        *reinterpret_cast<int32_t*>(target + 1) =
            static_cast<int32_t>(reinterpret_cast<BYTE*>(detourFunc) - (target + 5));
        for (size_t i = 5; i < stolenBytes; ++i) target[i] = 0x90; // nop

        VirtualProtect(target, stolenBytes, oldProtect, &oldProtect);
        FlushInstructionCache(GetCurrentProcess(), target, stolenBytes);
        return trampoline;
    }

    typedef HMODULE (WINAPI* LoadLibraryA_t)(LPCSTR);
    typedef HMODULE (WINAPI* LoadLibraryW_t)(LPCWSTR);
    typedef HMODULE (WINAPI* LoadLibraryExA_t)(LPCSTR, HANDLE, DWORD);
    typedef HMODULE (WINAPI* LoadLibraryExW_t)(LPCWSTR, HANDLE, DWORD);

    typedef LSTATUS (WINAPI* RegQueryValueExA_t)(HKEY, LPCSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
    typedef LSTATUS (WINAPI* RegQueryValueExW_t)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);

    typedef void (WINAPI* GetSystemInfo_t)(LPSYSTEM_INFO);
    typedef void (WINAPI* GetNativeSystemInfo_t)(LPSYSTEM_INFO);

    LoadLibraryA_t        OrigLoadLibraryA        = nullptr;
    LoadLibraryW_t        OrigLoadLibraryW        = nullptr;
    LoadLibraryExA_t      OrigLoadLibraryExA      = nullptr;
    LoadLibraryExW_t      OrigLoadLibraryExW      = nullptr;
    RegQueryValueExA_t    OrigRegQueryValueExA    = nullptr;
    RegQueryValueExW_t    OrigRegQueryValueExW    = nullptr;
    GetSystemInfo_t       OrigGetSystemInfo       = nullptr;
    GetNativeSystemInfo_t OrigGetNativeSystemInfo = nullptr;
    bool IsBlockedPhysXA(LPCSTR name) {
        if (!name) return false;
        return (_stricmp(name, "PhysXDevice.dll") == 0 || strstr(name, "PhysXDevice") != nullptr);
    }

    bool IsBlockedPhysXW(LPCWSTR name) {
        if (!name) return false;
        return (_wcsicmp(name, L"PhysXDevice.dll") == 0 || wcsstr(name, L"PhysXDevice") != nullptr);
    }

    HMODULE WINAPI HookedLoadLibraryA(LPCSTR lpLibFileName) {
        if (IsBlockedPhysXA(lpLibFileName)) { SetLastError(ERROR_MOD_NOT_FOUND); return nullptr; }
        return OrigLoadLibraryA(lpLibFileName);
    }

    HMODULE WINAPI HookedLoadLibraryW(LPCWSTR lpLibFileName) {
        if (IsBlockedPhysXW(lpLibFileName)) { SetLastError(ERROR_MOD_NOT_FOUND); return nullptr; }
        return OrigLoadLibraryW(lpLibFileName);
    }

    HMODULE WINAPI HookedLoadLibraryExA(LPCSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
        if (IsBlockedPhysXA(lpLibFileName)) { SetLastError(ERROR_MOD_NOT_FOUND); return nullptr; }
        return OrigLoadLibraryExA(lpLibFileName, hFile, dwFlags);
    }

    HMODULE WINAPI HookedLoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
        if (IsBlockedPhysXW(lpLibFileName)) { SetLastError(ERROR_MOD_NOT_FOUND); return nullptr; }
        return OrigLoadLibraryExW(lpLibFileName, hFile, dwFlags);
    }

    LSTATUS WINAPI HookedRegQueryValueExA(HKEY hKey, LPCSTR lpValueName, LPDWORD lpReserved, LPDWORD lpType, LPBYTE lpData, LPDWORD lpcbData) {
        if (lpValueName) {
            if (_stricmp(lpValueName, "ProcessorNameString") == 0) {
                const char* fakeCpu = "AMD Athlon(tm) 64 Processor 3000+";
                DWORD len = static_cast<DWORD>(strlen(fakeCpu)) + 1;
                if (lpType) *lpType = REG_SZ;
                if (lpcbData) {
                    if (!lpData) { *lpcbData = len; return ERROR_SUCCESS; }
                    if (*lpcbData < len) { *lpcbData = len; return ERROR_MORE_DATA; }
                    memcpy(lpData, fakeCpu, len);
                    *lpcbData = len;
                }
                return ERROR_SUCCESS;
            }
            if (_stricmp(lpValueName, "~MHz") == 0) {
                DWORD fakeMhz = 1800;
                if (lpType) *lpType = REG_DWORD;
                if (lpcbData) {
                    if (!lpData) { *lpcbData = sizeof(DWORD); return ERROR_SUCCESS; }
                    if (*lpcbData < sizeof(DWORD)) { *lpcbData = sizeof(DWORD); return ERROR_MORE_DATA; }
                    memcpy(lpData, &fakeMhz, sizeof(DWORD));
                    *lpcbData = sizeof(DWORD);
                }
                return ERROR_SUCCESS;
            }
        }
        return OrigRegQueryValueExA(hKey, lpValueName, lpReserved, lpType, lpData, lpcbData);
    }

    LSTATUS WINAPI HookedRegQueryValueExW(HKEY hKey, LPCWSTR lpValueName, LPDWORD lpReserved, LPDWORD lpType, LPBYTE lpData, LPDWORD lpcbData) {
        if (lpValueName) {
            if (_wcsicmp(lpValueName, L"ProcessorNameString") == 0) {
                const wchar_t* fakeCpu = L"AMD Athlon(tm) 64 Processor 3000+";
                DWORD bytes = static_cast<DWORD>(wcslen(fakeCpu) + 1) * sizeof(wchar_t);
                if (lpType) *lpType = REG_SZ;
                if (lpcbData) {
                    if (!lpData) { *lpcbData = bytes; return ERROR_SUCCESS; }
                    if (*lpcbData < bytes) { *lpcbData = bytes; return ERROR_MORE_DATA; }
                    memcpy(lpData, fakeCpu, bytes);
                    *lpcbData = bytes;
                }
                return ERROR_SUCCESS;
            }
            if (_wcsicmp(lpValueName, L"~MHz") == 0) {
                DWORD fakeMhz = 1800;
                if (lpType) *lpType = REG_DWORD;
                if (lpcbData) {
                    if (!lpData) { *lpcbData = sizeof(DWORD); return ERROR_SUCCESS; }
                    if (*lpcbData < sizeof(DWORD)) { *lpcbData = sizeof(DWORD); return ERROR_MORE_DATA; }
                    memcpy(lpData, &fakeMhz, sizeof(DWORD));
                    *lpcbData = sizeof(DWORD);
                }
                return ERROR_SUCCESS;
            }
        }
        return OrigRegQueryValueExW(hKey, lpValueName, lpReserved, lpType, lpData, lpcbData);
    }

    void ApplySingleCoreSpoof(LPSYSTEM_INFO lpSystemInfo) {
        if (!lpSystemInfo) return;
        lpSystemInfo->dwNumberOfProcessors = 1;
        lpSystemInfo->dwActiveProcessorMask = 1;
    }

    void WINAPI HookedGetSystemInfo(LPSYSTEM_INFO lpSystemInfo) {
        OrigGetSystemInfo(lpSystemInfo);
        ApplySingleCoreSpoof(lpSystemInfo);
    }

    void WINAPI HookedGetNativeSystemInfo(LPSYSTEM_INFO lpSystemInfo) {
        OrigGetNativeSystemInfo(lpSystemInfo);
        ApplySingleCoreSpoof(lpSystemInfo);
    }
}

void InitHardwareSpoof() {
    HMODULE hKernel32 = GetModuleHandleA("kernel32.dll");
    HMODULE hAdvapi32 = LoadLibraryA("advapi32.dll");

    if (hKernel32) {
        OrigLoadLibraryA        = reinterpret_cast<LoadLibraryA_t>(InstallInlineHook(GetProcAddress(hKernel32, "LoadLibraryA"), reinterpret_cast<void*>(HookedLoadLibraryA)));
        OrigLoadLibraryW        = reinterpret_cast<LoadLibraryW_t>(InstallInlineHook(GetProcAddress(hKernel32, "LoadLibraryW"), reinterpret_cast<void*>(HookedLoadLibraryW)));
        OrigLoadLibraryExA      = reinterpret_cast<LoadLibraryExA_t>(InstallInlineHook(GetProcAddress(hKernel32, "LoadLibraryExA"), reinterpret_cast<void*>(HookedLoadLibraryExA)));
        OrigLoadLibraryExW      = reinterpret_cast<LoadLibraryExW_t>(InstallInlineHook(GetProcAddress(hKernel32, "LoadLibraryExW"), reinterpret_cast<void*>(HookedLoadLibraryExW)));
        OrigGetSystemInfo       = reinterpret_cast<GetSystemInfo_t>(InstallInlineHook(GetProcAddress(hKernel32, "GetSystemInfo"), reinterpret_cast<void*>(HookedGetSystemInfo)));
        OrigGetNativeSystemInfo = reinterpret_cast<GetNativeSystemInfo_t>(InstallInlineHook(GetProcAddress(hKernel32, "GetNativeSystemInfo"), reinterpret_cast<void*>(HookedGetNativeSystemInfo)));
    }

    if (hAdvapi32) {
        OrigRegQueryValueExA    = reinterpret_cast<RegQueryValueExA_t>(InstallInlineHook(GetProcAddress(hAdvapi32, "RegQueryValueExA"), reinterpret_cast<void*>(HookedRegQueryValueExA)));
        OrigRegQueryValueExW    = reinterpret_cast<RegQueryValueExW_t>(InstallInlineHook(GetProcAddress(hAdvapi32, "RegQueryValueExW"), reinterpret_cast<void*>(HookedRegQueryValueExW)));
    }
}
