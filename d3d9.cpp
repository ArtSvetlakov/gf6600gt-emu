#include <windows.h>
#include <d3d9.h>
#include "hw_spoof.h"
#include <cstdio>
#include <cmath>
#include <algorithm>


typedef IDirect3D9* (WINAPI* Direct3DCreate9_t)(UINT SDKVersion);
Direct3DCreate9_t OriginalDirect3DCreate9 = nullptr;
HMODULE hOriginalD3D9 = nullptr;
bool g_IsInitialized = false;

// Эталонные константы GeForce 6600 GT (256 MB, NV43, 128-bit)
const float g_PolygonDelayMs   = 0.000032f; // Нагрузка 3 вершинных конвейеров
const float g_BaseFrameDelayMs = 2.0f;      // Базовый оверхед шины AGP/PCI-E
const float g_DrawCallDelayMs  = 0.0015f;   // Накладные расходы драйвера ForceWare 2005 г.
const UINT  g_MaxVramMB        = 256;       // Лимит видеопамяти

// Эталон одноядерного Athlon 64 3000+ (1.8 ГГц)
const float g_CpuTargetScore   = 1150.0f;

// Динамическое состояние текущего кадра
UINT   g_TrianglesInFrame      = 0;
UINT   g_DrawCallsInFrame      = 0;
UINT   g_AlphaBlendedDraws     = 0; // Прозрачность, дым, эффекты (Overdraw)
UINT   g_RenderTargetSwitches  = 0; // Отражения воды, тени, HDR/Bloom
UINT   g_MaxViewportPixelsInFrame = 0;
UINT   g_ScreenPixels          = 1024 * 768;
bool   g_SoftwareVertexMode    = false;
bool   g_HasActivePixelShader  = false;
bool   g_AlphaBlendEnabled     = false;
double g_MsaaMultiplier        = 1.0;
DWORD  g_MaxAnisotropy         = 1;

volatile bool g_KeepStalling   = true;
HANDLE g_StallerThread = nullptr;
double g_ThrottleRatio         = 0.0;

void UpdateMsaaMultiplier(D3DMULTISAMPLE_TYPE msType) {
    if (msType <= D3DMULTISAMPLE_NONE) g_MsaaMultiplier = 1.0;
    else if (msType <= D3DMULTISAMPLE_2_SAMPLES) g_MsaaMultiplier = 1.4;
    else if (msType <= D3DMULTISAMPLE_4_SAMPLES) g_MsaaMultiplier = 2.1;
    else g_MsaaMultiplier = 3.2;
}

LARGE_INTEGER g_SceneStartTick = { 0 };

void UpdateDynamicCpuThrottle() {
    static double smoothedRatio = -1.0;
    static uint32_t cacheSim[65536] = { 0 };
    LARGE_INTEGER freq, start, now;
    QueryPerformanceFrequency(&freq);

    double microTicks = 0.00005 * freq.QuadPart; // 50 микросекунд
    volatile uint32_t state = 0x12345678;
    long iterations = 0;

    QueryPerformanceCounter(&start);
    do {
        for (int i = 0; i < 100; ++i) {
            state = state * 1664525u + 1013904223u;
            uint32_t idx = (state >> 16) & 65535u;
			cacheSim[idx] ^= (state + i);
			state += cacheSim[(idx + 17) & 65535u];
        }
        iterations++;
        QueryPerformanceCounter(&now);
    } while ((now.QuadPart - start.QuadPart) < microTicks);

    double currentScore = (double)iterations * 100.0;

    // Эталон для Athlon 64 3000+ под этот целочисленный тест:
    // На Xeon X3470 при текущих настройках он даст ~0.70.
    // Если на Xeon в логе Throttle будет чуть выше или ниже 0.70 — просто подправьте эту цифру:
    const double targetIntScore = 500.0;

    double instantRatio = 0.0;
    if (currentScore > targetIntScore) {
        instantRatio = 1.0 - (targetIntScore / currentScore);
        instantRatio = (std::min)(0.88, instantRatio); // Высокий защитный потолок для будущих CPU
    }

    if (smoothedRatio < 0.0) {
        smoothedRatio = instantRatio;
    } else {
        smoothedRatio = (smoothedRatio * 0.95) + (instantRatio * 0.05);
    }

    g_ThrottleRatio = smoothedRatio;
}


DWORD WINAPI CpuStallerThread(LPVOID lpParam) {
    SetThreadAffinityMask(GetCurrentThread(), 1);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    LARGE_INTEGER freq, cycleStart, now;
    QueryPerformanceFrequency(&freq);
    double quantumTicks = 0.004 * freq.QuadPart;

    while (g_KeepStalling) {
        if (g_ThrottleRatio <= 0.01) { Sleep(50); continue; }
        QueryPerformanceCounter(&cycleStart);
        double busyTicks = quantumTicks * g_ThrottleRatio;
        do { QueryPerformanceCounter(&now); } while ((now.QuadPart - cycleStart.QuadPart) < busyTicks);
        Sleep(2);
    }
    return 0;
}

void SpinWaitMs(double milliseconds) {
    if (milliseconds <= 0.0) return;
    LARGE_INTEGER freq, start, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);
    double targetTicks = (milliseconds / 1000.0) * freq.QuadPart;
    do { QueryPerformanceCounter(&now); } while ((now.QuadPart - start.QuadPart) < targetTicks);
}

class ProxyDevice9 : public IDirect3DDevice9 {
private:
    IDirect3DDevice9* m_orig;
public:
    ProxyDevice9(IDirect3DDevice9* orig) : m_orig(orig) {}

    HRESULT __stdcall QueryInterface(REFIID riid, void** ppvObj) { return m_orig->QueryInterface(riid, ppvObj); }
    ULONG __stdcall AddRef() { return m_orig->AddRef(); }
    ULONG __stdcall Release() {
        ULONG count = m_orig->Release();
        if (count == 0) delete this;
        return count;
    }

    HRESULT __stdcall TestCooperativeLevel() { return m_orig->TestCooperativeLevel(); }
    UINT __stdcall GetAvailableTextureMem() {
        UINT realMem = m_orig->GetAvailableTextureMem();
        UINT maxBytes = g_MaxVramMB * 1024 * 1024;
        return (std::min)(realMem, maxBytes);
    }
    HRESULT __stdcall EvictManagedResources() { return m_orig->EvictManagedResources(); }
    HRESULT __stdcall GetDirect3D(IDirect3D9** ppD3D9) { return m_orig->GetDirect3D(ppD3D9); }
    HRESULT __stdcall GetDeviceCaps(D3DCAPS9* pCaps) { return m_orig->GetDeviceCaps(pCaps); }
    HRESULT __stdcall GetDisplayMode(UINT iSwapChain, D3DDISPLAYMODE* pMode) { return m_orig->GetDisplayMode(iSwapChain, pMode); }
    HRESULT __stdcall GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS *pParameters) { return m_orig->GetCreationParameters(pParameters); }
    HRESULT __stdcall SetCursorProperties(UINT XHotSpot, UINT YHotSpot, IDirect3DSurface9* pCursorBitmap) { return m_orig->SetCursorProperties(XHotSpot, YHotSpot, pCursorBitmap); }
    void __stdcall SetCursorPosition(int X, int Y, DWORD Flags) { m_orig->SetCursorPosition(X, Y, Flags); }
    BOOL __stdcall ShowCursor(BOOL bShow) { return m_orig->ShowCursor(bShow); }
    HRESULT __stdcall CreateAdditionalSwapChain(D3DPRESENT_PARAMETERS* pPresentationParameters, IDirect3DSwapChain9** pSwapChain) { return m_orig->CreateAdditionalSwapChain(pPresentationParameters, pSwapChain); }
    HRESULT __stdcall GetSwapChain(UINT iSwapChain, IDirect3DSwapChain9** pSwapChain) { return m_orig->GetSwapChain(iSwapChain, pSwapChain); }
    UINT __stdcall GetNumberOfSwapChains() { return m_orig->GetNumberOfSwapChains(); }
    HRESULT __stdcall Reset(D3DPRESENT_PARAMETERS* pPresentationParameters) {
        if (pPresentationParameters) {
            if (pPresentationParameters->BackBufferWidth > 0 && pPresentationParameters->BackBufferHeight > 0) {
                g_ScreenPixels = pPresentationParameters->BackBufferWidth * pPresentationParameters->BackBufferHeight;
            }
            UpdateMsaaMultiplier(pPresentationParameters->MultiSampleType);
        }
        return m_orig->Reset(pPresentationParameters);
    }
    HRESULT __stdcall Present(CONST RECT* pSourceRect, CONST RECT* pDestRect, HWND hDestWindowOverride, CONST RGNDATA* pDirtyRegion) { return m_orig->Present(pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion); }
    HRESULT __stdcall GetBackBuffer(UINT iSwapChain, UINT iBackBuffer, D3DBACKBUFFER_TYPE Type, IDirect3DSurface9** ppBackBuffer) { return m_orig->GetBackBuffer(iSwapChain, iBackBuffer, Type, ppBackBuffer); }
    HRESULT __stdcall GetRasterStatus(UINT iSwapChain, D3DRASTER_STATUS* pRasterStatus) { return m_orig->GetRasterStatus(iSwapChain, pRasterStatus); }
    HRESULT __stdcall SetDialogBoxMode(BOOL bEnableDialogs) { return m_orig->SetDialogBoxMode(bEnableDialogs); }
    void __stdcall SetGammaRamp(UINT iSwapChain, DWORD Flags, CONST D3DGAMMARAMP* pRamp) { m_orig->SetGammaRamp(iSwapChain, Flags, pRamp); }
    void __stdcall GetGammaRamp(UINT iSwapChain, D3DGAMMARAMP* pRamp) { m_orig->GetGammaRamp(iSwapChain, pRamp); }
    HRESULT __stdcall CreateTexture(UINT Width, UINT Height, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DTexture9** ppTexture, HANDLE* pSharedHandle) { return m_orig->CreateTexture(Width, Height, Levels, Usage, Format, Pool, ppTexture, pSharedHandle); }
    HRESULT __stdcall CreateVolumeTexture(UINT Width, UINT Height, UINT Depth, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DVolumeTexture9** ppVolumeTexture, HANDLE* pSharedHandle) { return m_orig->CreateVolumeTexture(Width, Height, Depth, Levels, Usage, Format, Pool, ppVolumeTexture, pSharedHandle); }
    HRESULT __stdcall CreateCubeTexture(UINT EdgeLength, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DCubeTexture9** ppCubeTexture, HANDLE* pSharedHandle) { return m_orig->CreateCubeTexture(EdgeLength, Levels, Usage, Format, Pool, ppCubeTexture, pSharedHandle); }
    HRESULT __stdcall CreateVertexBuffer(UINT Length, DWORD Usage, DWORD FVF, D3DPOOL Pool, IDirect3DVertexBuffer9** ppVertexBuffer, HANDLE* pSharedHandle) { return m_orig->CreateVertexBuffer(Length, Usage, FVF, Pool, ppVertexBuffer, pSharedHandle); }
    HRESULT __stdcall CreateIndexBuffer(UINT Length, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DIndexBuffer9** ppIndexBuffer, HANDLE* pSharedHandle) { return m_orig->CreateIndexBuffer(Length, Usage, Format, Pool, ppIndexBuffer, pSharedHandle); }
    HRESULT __stdcall CreateRenderTarget(UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality, BOOL Lockable, IDirect3DSurface9** ppSurface, HANDLE* pSharedHandle) { return m_orig->CreateRenderTarget(Width, Height, Format, MultiSample, MultisampleQuality, Lockable, ppSurface, pSharedHandle); }
    HRESULT __stdcall CreateDepthStencilSurface(UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality, BOOL Discard, IDirect3DSurface9** ppSurface, HANDLE* pSharedHandle) { return m_orig->CreateDepthStencilSurface(Width, Height, Format, MultiSample, MultisampleQuality, Discard, ppSurface, pSharedHandle); }
    HRESULT __stdcall UpdateSurface(IDirect3DSurface9* pSourceSurface, CONST RECT* pSourceRect, IDirect3DSurface9* pDestinationSurface, CONST POINT* pDestPoint) { return m_orig->UpdateSurface(pSourceSurface, pSourceRect, pDestinationSurface, pDestPoint); }
    HRESULT __stdcall UpdateTexture(IDirect3DBaseTexture9* pSourceTexture, IDirect3DBaseTexture9* pDestinationTexture) { return m_orig->UpdateTexture(pSourceTexture, pDestinationTexture); }
    HRESULT __stdcall GetRenderTargetData(IDirect3DSurface9* pRenderTarget, IDirect3DSurface9* pDestSurface) { return m_orig->GetRenderTargetData(pRenderTarget, pDestSurface); }
    HRESULT __stdcall GetFrontBufferData(UINT iSwapChain, IDirect3DSurface9* pDestSurface) { return m_orig->GetFrontBufferData(iSwapChain, pDestSurface); }
    HRESULT __stdcall StretchRect(IDirect3DSurface9* pSourceSurface, CONST RECT* pSourceRect, IDirect3DSurface9* pDestSurface, CONST RECT* pDestRect, D3DTEXTUREFILTERTYPE Filter) { return m_orig->StretchRect(pSourceSurface, pSourceRect, pDestSurface, pDestRect, Filter); }
    HRESULT __stdcall ColorFill(IDirect3DSurface9* pSurface, CONST RECT* pRect, D3DCOLOR color) { return m_orig->ColorFill(pSurface, pRect, color); }
    HRESULT __stdcall CreateOffscreenPlainSurface(UINT Width, UINT Height, D3DFORMAT Format, D3DPOOL Pool, IDirect3DSurface9** ppSurface, HANDLE* pSharedHandle) { return m_orig->CreateOffscreenPlainSurface(Width, Height, Format, Pool, ppSurface, pSharedHandle); }
    HRESULT __stdcall SetRenderTarget(DWORD RenderTargetIndex, IDirect3DSurface9* pRenderTarget) {
        g_RenderTargetSwitches++; // Отражения воды, тени, постобработка HDR/Bloom
        return m_orig->SetRenderTarget(RenderTargetIndex, pRenderTarget);
    }
    HRESULT __stdcall GetRenderTarget(DWORD RenderTargetIndex, IDirect3DSurface9** ppRenderTarget) { return m_orig->GetRenderTarget(RenderTargetIndex, ppRenderTarget); }
    HRESULT __stdcall SetDepthStencilSurface(IDirect3DSurface9* pNewZStencil) { return m_orig->SetDepthStencilSurface(pNewZStencil); }
    HRESULT __stdcall GetDepthStencilSurface(IDirect3DSurface9** ppZStencilSurface) { return m_orig->GetDepthStencilSurface(ppZStencilSurface); }
    HRESULT __stdcall BeginScene() {
        QueryPerformanceCounter(&g_SceneStartTick);
        return m_orig->BeginScene();
    }

    HRESULT __stdcall EndScene() {
        UpdateDynamicCpuThrottle();

        if (!g_SoftwareVertexMode) {
            if (g_MaxViewportPixelsInFrame > 0) {
                g_ScreenPixels = g_MaxViewportPixelsInFrame;
                g_MaxViewportPixelsInFrame = 0;
            }
            double resRatio = (double)g_ScreenPixels / 786432.0;
            double bandwidthMultiplier = (resRatio > 1.2) ? std::pow(resRatio, 1.15) : resRatio;
            double shaderMultiplier = g_HasActivePixelShader ? 1.8 : 1.0;

            double afMultiplier = 1.0;
            if (g_MaxAnisotropy >= 16) afMultiplier = 1.15;
            else if (g_MaxAnisotropy >= 8) afMultiplier = 1.08;
            else if (g_MaxAnisotropy >= 4) afMultiplier = 1.04;

            double fillratePenalty = 1.4 * bandwidthMultiplier * shaderMultiplier * g_MsaaMultiplier * afMultiplier;
            double geometryPenalty = g_TrianglesInFrame * g_PolygonDelayMs;
            double drawCallPenalty = g_DrawCallsInFrame * g_DrawCallDelayMs;
            double effectsPenalty = (g_RenderTargetSwitches * 0.08 * bandwidthMultiplier) + (g_AlphaBlendedDraws * 0.0015 * bandwidthMultiplier);

            double targetGpuDelayMs = g_BaseFrameDelayMs + fillratePenalty + geometryPenalty + drawCallPenalty + effectsPenalty;

            LARGE_INTEGER freq, now;
            QueryPerformanceFrequency(&freq);
            QueryPerformanceCounter(&now);
            double actualSceneMs = (double)(now.QuadPart - g_SceneStartTick.QuadPart) * 1000.0 / (double)freq.QuadPart;

            double remainingDelay = targetGpuDelayMs - (actualSceneMs * 0.5);
            if (remainingDelay > 0.0) {
                SpinWaitMs(remainingDelay);
            }

        }
		

        // Сбрасываем все счетчики и флаги для следующего кадра!
        g_TrianglesInFrame = 0;
        g_DrawCallsInFrame = 0;
        g_AlphaBlendedDraws = 0;
        g_RenderTargetSwitches = 0;
        g_HasActivePixelShader = false;
        g_MaxAnisotropy = 1;

        return m_orig->EndScene();
    }
    HRESULT __stdcall Clear(DWORD Count, CONST D3DRECT* pRects, DWORD Flags, D3DCOLOR Color, float Z, DWORD Stencil) { return m_orig->Clear(Count, pRects, Flags, Color, Z, Stencil); }
    HRESULT __stdcall SetTransform(D3DTRANSFORMSTATETYPE State, CONST D3DMATRIX* pMatrix) { return m_orig->SetTransform(State, pMatrix); }
    HRESULT __stdcall GetTransform(D3DTRANSFORMSTATETYPE State, D3DMATRIX* pMatrix) { return m_orig->GetTransform(State, pMatrix); }
    HRESULT __stdcall MultiplyTransform(D3DTRANSFORMSTATETYPE State, CONST D3DMATRIX* pMatrix) { return m_orig->MultiplyTransform(State, pMatrix); }
	HRESULT __stdcall SetViewport(CONST D3DVIEWPORT9* pViewport) {
        if (pViewport && pViewport->Width >= 640 && pViewport->Height >= 480) {
            UINT vpPixels = pViewport->Width * pViewport->Height;
            if (vpPixels > g_MaxViewportPixelsInFrame) {
                g_MaxViewportPixelsInFrame = vpPixels;
            }
        }
        return m_orig->SetViewport(pViewport);
    }
    HRESULT __stdcall GetViewport(D3DVIEWPORT9* pViewport) { return m_orig->GetViewport(pViewport); }
    HRESULT __stdcall SetMaterial(CONST D3DMATERIAL9* pMaterial) { return m_orig->SetMaterial(pMaterial); }
    HRESULT __stdcall GetMaterial(D3DMATERIAL9* pMaterial) { return m_orig->GetMaterial(pMaterial); }
    HRESULT __stdcall SetLight(DWORD Index, CONST D3DLIGHT9* pLight) { return m_orig->SetLight(Index, pLight); }
    HRESULT __stdcall GetLight(DWORD Index, D3DLIGHT9* pLight) { return m_orig->GetLight(Index, pLight); }
    HRESULT __stdcall LightEnable(DWORD Index, BOOL Enable) { return m_orig->LightEnable(Index, Enable); }
    HRESULT __stdcall GetLightEnable(DWORD Index, BOOL* pEnable) { return m_orig->GetLightEnable(Index, pEnable); }
    HRESULT __stdcall SetClipPlane(DWORD Index, CONST float* pPlane) { return m_orig->SetClipPlane(Index, pPlane); }
    HRESULT __stdcall GetClipPlane(DWORD Index, float* pPlane) { return m_orig->GetClipPlane(Index, pPlane); }
    HRESULT __stdcall SetRenderState(D3DRENDERSTATETYPE State, DWORD Value) {
        if (State == D3DRS_ALPHABLENDENABLE) {
            g_AlphaBlendEnabled = (Value != FALSE);
        }
        return m_orig->SetRenderState(State, Value);
    }
    HRESULT __stdcall GetRenderState(D3DRENDERSTATETYPE State, DWORD* pValue) { return m_orig->GetRenderState(State, pValue); }
    HRESULT __stdcall CreateStateBlock(D3DSTATEBLOCKTYPE Type, IDirect3DStateBlock9** ppSB) { return m_orig->CreateStateBlock(Type, ppSB); }
    HRESULT __stdcall BeginStateBlock() { return m_orig->BeginStateBlock(); }
    HRESULT __stdcall EndStateBlock(IDirect3DStateBlock9** ppSB) { return m_orig->EndStateBlock(ppSB); }
    HRESULT __stdcall SetClipStatus(CONST D3DCLIPSTATUS9* pClipStatus) { return m_orig->SetClipStatus(pClipStatus); }
    HRESULT __stdcall GetClipStatus(D3DCLIPSTATUS9* pClipStatus) { return m_orig->GetClipStatus(pClipStatus); }
    HRESULT __stdcall GetTexture(DWORD Stage, IDirect3DBaseTexture9** ppTexture) { return m_orig->GetTexture(Stage, ppTexture); }
    HRESULT __stdcall SetTexture(DWORD Stage, IDirect3DBaseTexture9* pTexture) { return m_orig->SetTexture(Stage, pTexture); }
    HRESULT __stdcall GetTextureStageState(DWORD Stage, D3DTEXTURESTAGESTATETYPE Type, DWORD* pValue) { return m_orig->GetTextureStageState(Stage, Type, pValue); }
    HRESULT __stdcall SetTextureStageState(DWORD Stage, D3DTEXTURESTAGESTATETYPE Type, DWORD Value) { return m_orig->SetTextureStageState(Stage, Type, Value); }
    HRESULT __stdcall GetSamplerState(DWORD Sampler, D3DSAMPLERSTATETYPE Type, DWORD* pValue) { return m_orig->GetSamplerState(Sampler, Type, pValue); }
    HRESULT __stdcall SetSamplerState(DWORD Sampler, D3DSAMPLERSTATETYPE Type, DWORD Value) {
        if (Type == D3DSAMP_MAXANISOTROPY && Value > g_MaxAnisotropy) {
            g_MaxAnisotropy = Value;
        }
        return m_orig->SetSamplerState(Sampler, Type, Value);
    }
    HRESULT __stdcall ValidateDevice(DWORD* pNumPasses) { return m_orig->ValidateDevice(pNumPasses); }
    HRESULT __stdcall SetPaletteEntries(UINT PaletteNumber, CONST PALETTEENTRY* pEntries) { return m_orig->SetPaletteEntries(PaletteNumber, pEntries); }
    HRESULT __stdcall GetPaletteEntries(UINT PaletteNumber, PALETTEENTRY* pEntries) { return m_orig->GetPaletteEntries(PaletteNumber, pEntries); }
    HRESULT __stdcall SetCurrentTexturePalette(UINT PaletteNumber) { return m_orig->SetCurrentTexturePalette(PaletteNumber); }
    HRESULT __stdcall GetCurrentTexturePalette(UINT *PaletteNumber) { return m_orig->GetCurrentTexturePalette(PaletteNumber); }
    HRESULT __stdcall SetScissorRect(CONST RECT* pRect) { return m_orig->SetScissorRect(pRect); }
    HRESULT __stdcall GetScissorRect(RECT* pRect) { return m_orig->GetScissorRect(pRect); }
    HRESULT __stdcall SetSoftwareVertexProcessing(BOOL bSoftware) {
        g_SoftwareVertexMode = (bSoftware != FALSE);
        return m_orig->SetSoftwareVertexProcessing(bSoftware);
    }
    BOOL __stdcall GetSoftwareVertexProcessing() { return m_orig->GetSoftwareVertexProcessing(); }
    HRESULT __stdcall SetNPatchMode(float nSegments) { return m_orig->SetNPatchMode(nSegments); }
    float __stdcall GetNPatchMode() { return m_orig->GetNPatchMode(); }
    HRESULT __stdcall DrawPrimitive(D3DPRIMITIVETYPE PrimitiveType, UINT StartVertex, UINT PrimitiveCount) {
        g_TrianglesInFrame += PrimitiveCount * 2;
        g_DrawCallsInFrame++;
        if (g_AlphaBlendEnabled) g_AlphaBlendedDraws++;
        return m_orig->DrawPrimitive(PrimitiveType, StartVertex, PrimitiveCount);
    }
    HRESULT __stdcall DrawIndexedPrimitive(D3DPRIMITIVETYPE Type, INT BaseVertexIndex, UINT MinVertexIndex, UINT NumVertices, UINT startIndex, UINT primCount) {
        g_TrianglesInFrame += primCount;
        g_DrawCallsInFrame++;
        if (g_AlphaBlendEnabled) g_AlphaBlendedDraws++;
        return m_orig->DrawIndexedPrimitive(Type, BaseVertexIndex, MinVertexIndex, NumVertices, startIndex, primCount);
    }
    HRESULT __stdcall DrawPrimitiveUP(D3DPRIMITIVETYPE PrimitiveType, UINT PrimitiveCount, CONST void* pVertexStreamZeroData, UINT VertexStreamZeroStride) {
        g_TrianglesInFrame += PrimitiveCount * 2;
        g_DrawCallsInFrame++;
        if (g_AlphaBlendEnabled) g_AlphaBlendedDraws++;
        return m_orig->DrawPrimitiveUP(PrimitiveType, PrimitiveCount, pVertexStreamZeroData, VertexStreamZeroStride);
    }
    HRESULT __stdcall DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE PrimitiveType, UINT MinVertexIndex, UINT NumVertices, UINT PrimitiveCount, CONST void* pIndexData, D3DFORMAT IndexDataFormat, CONST void* pVertexStreamZeroData, UINT VertexStreamZeroStride) {
        g_TrianglesInFrame += PrimitiveCount;
        g_DrawCallsInFrame++;
        if (g_AlphaBlendEnabled) g_AlphaBlendedDraws++;
        return m_orig->DrawIndexedPrimitiveUP(PrimitiveType, MinVertexIndex, NumVertices, PrimitiveCount, pIndexData, IndexDataFormat, pVertexStreamZeroData, VertexStreamZeroStride);
    }
    HRESULT __stdcall ProcessVertices(UINT SrcStartIndex, UINT DestIndex, UINT VertexCount, IDirect3DVertexBuffer9* pDestBuffer, IDirect3DVertexDeclaration9* pVertexDeclaration, DWORD Flags) { return m_orig->ProcessVertices(SrcStartIndex, DestIndex, VertexCount, pDestBuffer, pVertexDeclaration, Flags); }
    HRESULT __stdcall CreateVertexDeclaration(CONST D3DVERTEXELEMENT9* pVertexElements, IDirect3DVertexDeclaration9** ppDecl) { return m_orig->CreateVertexDeclaration(pVertexElements, ppDecl); }
    HRESULT __stdcall SetVertexDeclaration(IDirect3DVertexDeclaration9* pDecl) { return m_orig->SetVertexDeclaration(pDecl); }
    HRESULT __stdcall GetVertexDeclaration(IDirect3DVertexDeclaration9** ppDecl) { return m_orig->GetVertexDeclaration(ppDecl); }
    HRESULT __stdcall SetFVF(DWORD FVF) { return m_orig->SetFVF(FVF); }
    HRESULT __stdcall GetFVF(DWORD* pFVF) { return m_orig->GetFVF(pFVF); }
    HRESULT __stdcall CreateVertexShader(CONST DWORD* pFunction, IDirect3DVertexShader9** ppShader) { return m_orig->CreateVertexShader(pFunction, ppShader); }
    HRESULT __stdcall SetVertexShader(IDirect3DVertexShader9* pShader) { return m_orig->SetVertexShader(pShader); }
    HRESULT __stdcall GetVertexShader(IDirect3DVertexShader9** ppShader) { return m_orig->GetVertexShader(ppShader); }
    HRESULT __stdcall SetVertexShaderConstantF(UINT StartRegister, CONST float* pConstantData, UINT Vector4fCount) { return m_orig->SetVertexShaderConstantF(StartRegister, pConstantData, Vector4fCount); }
    HRESULT __stdcall GetVertexShaderConstantF(UINT StartRegister, float* pConstantData, UINT Vector4fCount) { return m_orig->GetVertexShaderConstantF(StartRegister, pConstantData, Vector4fCount); }
    HRESULT __stdcall SetVertexShaderConstantI(UINT StartRegister, CONST int* pConstantData, UINT Vector4iCount) { return m_orig->SetVertexShaderConstantI(StartRegister, pConstantData, Vector4iCount); }
    HRESULT __stdcall GetVertexShaderConstantI(UINT StartRegister, int* pConstantData, UINT Vector4iCount) { return m_orig->GetVertexShaderConstantI(StartRegister, pConstantData, Vector4iCount); }
    HRESULT __stdcall SetVertexShaderConstantB(UINT StartRegister, CONST BOOL* pConstantData, UINT BoolCount) { return m_orig->SetVertexShaderConstantB(StartRegister, pConstantData, BoolCount); }
    HRESULT __stdcall GetVertexShaderConstantB(UINT StartRegister, BOOL* pConstantData, UINT BoolCount) { return m_orig->GetVertexShaderConstantB(StartRegister, pConstantData, BoolCount); }
    HRESULT __stdcall SetStreamSource(UINT StreamNumber, IDirect3DVertexBuffer9* pStreamData, UINT OffsetInBytes, UINT Stride) { return m_orig->SetStreamSource(StreamNumber, pStreamData, OffsetInBytes, Stride); }
    HRESULT __stdcall GetStreamSource(UINT StreamNumber, IDirect3DVertexBuffer9** ppStreamData, UINT* pOffsetInBytes, UINT* pStride) { return m_orig->GetStreamSource(StreamNumber, ppStreamData, pOffsetInBytes, pStride); }
    HRESULT __stdcall SetStreamSourceFreq(UINT StreamNumber, UINT Setting) { return m_orig->SetStreamSourceFreq(StreamNumber, Setting); }
    HRESULT __stdcall GetStreamSourceFreq(UINT StreamNumber, UINT* pSetting) { return m_orig->GetStreamSourceFreq(StreamNumber, pSetting); }
    HRESULT __stdcall SetIndices(IDirect3DIndexBuffer9* pIndexData) { return m_orig->SetIndices(pIndexData); }
    HRESULT __stdcall GetIndices(IDirect3DIndexBuffer9** ppIndexData) { return m_orig->GetIndices(ppIndexData); }
    HRESULT __stdcall CreatePixelShader(CONST DWORD* pFunction, IDirect3DPixelShader9** ppShader) { return m_orig->CreatePixelShader(pFunction, ppShader); }
    HRESULT __stdcall SetPixelShader(IDirect3DPixelShader9* pShader) {
        g_HasActivePixelShader = (pShader != nullptr);
        return m_orig->SetPixelShader(pShader);
    }
    HRESULT __stdcall GetPixelShader(IDirect3DPixelShader9** ppShader) { return m_orig->GetPixelShader(ppShader); }
    HRESULT __stdcall SetPixelShaderConstantF(UINT StartRegister, CONST float* pConstantData, UINT Vector4fCount) { return m_orig->SetPixelShaderConstantF(StartRegister, pConstantData, Vector4fCount); }
    HRESULT __stdcall GetPixelShaderConstantF(UINT StartRegister, float* pConstantData, UINT Vector4fCount) { return m_orig->GetPixelShaderConstantF(StartRegister, pConstantData, Vector4fCount); }
    HRESULT __stdcall SetPixelShaderConstantI(UINT StartRegister, CONST int* pConstantData, UINT Vector4iCount) { return m_orig->SetPixelShaderConstantI(StartRegister, pConstantData, Vector4iCount); }
    HRESULT __stdcall GetPixelShaderConstantI(UINT StartRegister, int* pConstantData, UINT Vector4iCount) { return m_orig->GetPixelShaderConstantI(StartRegister, pConstantData, Vector4iCount); }
    HRESULT __stdcall SetPixelShaderConstantB(UINT StartRegister, CONST BOOL* pConstantData, UINT BoolCount) { return m_orig->SetPixelShaderConstantB(StartRegister, pConstantData, BoolCount); }
    HRESULT __stdcall GetPixelShaderConstantB(UINT StartRegister, BOOL* pConstantData, UINT BoolCount) { return m_orig->GetPixelShaderConstantB(StartRegister, pConstantData, BoolCount); }
    HRESULT __stdcall DrawRectPatch(UINT Handle, CONST float* pNumSegs, CONST D3DRECTPATCH_INFO* pRectPatchInfo) { return m_orig->DrawRectPatch(Handle, pNumSegs, pRectPatchInfo); }
    HRESULT __stdcall DrawTriPatch(UINT Handle, CONST float* pNumSegs, CONST D3DTRIPATCH_INFO* pTriPatchInfo) { return m_orig->DrawTriPatch(Handle, pNumSegs, pTriPatchInfo); }
    HRESULT __stdcall DeletePatch(UINT Handle) { return m_orig->DeletePatch(Handle); }
    HRESULT __stdcall CreateQuery(D3DQUERYTYPE Type, IDirect3DQuery9** ppQuery) { return m_orig->CreateQuery(Type, ppQuery); }
};
class ProxyDirect3D9 : public IDirect3D9 {
private:
    IDirect3D9* m_orig;
public:
    ProxyDirect3D9(IDirect3D9* orig) : m_orig(orig) {}
    HRESULT __stdcall QueryInterface(REFIID riid, void** ppvObj) { return m_orig->QueryInterface(riid, ppvObj); }
    ULONG __stdcall AddRef() { return m_orig->AddRef(); }
    ULONG __stdcall Release() { ULONG c = m_orig->Release(); if (c == 0) delete this; return c; }
    HRESULT __stdcall RegisterSoftwareDevice(void* pInitializeFunction) { return m_orig->RegisterSoftwareDevice(pInitializeFunction); }
    UINT __stdcall GetAdapterCount() { return m_orig->GetAdapterCount(); }
    HRESULT __stdcall GetAdapterIdentifier(UINT Adapter, DWORD Flags, D3DADAPTER_IDENTIFIER9* pIdentifier) {
        HRESULT hr = m_orig->GetAdapterIdentifier(Adapter, Flags, pIdentifier);
        if (SUCCEEDED(hr) && pIdentifier) {
            strcpy_s(pIdentifier->Description, "NVIDIA GeForce 6600 GT");
            strcpy_s(pIdentifier->Driver, "nv4_disp.dll");
            pIdentifier->VendorId = 0x10DE; // NVIDIA
            pIdentifier->DeviceId = 0x0140; // GeForce 6600 GT (NV43 PCI-E)
            pIdentifier->SubSysId = 0x00000000;
            pIdentifier->Revision = 0x00A2; // Ревизия чипа NV43 A2
            pIdentifier->DriverVersion.HighPart = MAKELONG(10, 6);
            pIdentifier->DriverVersion.LowPart  = MAKELONG(7772, 14);
        }
        return hr;
    }
    UINT __stdcall GetAdapterModeCount(UINT Adapter, D3DFORMAT Format) { return m_orig->GetAdapterModeCount(Adapter, Format); }
    HRESULT __stdcall EnumAdapterModes(UINT Adapter, D3DFORMAT Format, UINT Mode, D3DDISPLAYMODE* pMode) { return m_orig->EnumAdapterModes(Adapter, Format, Mode, pMode); }
    HRESULT __stdcall GetAdapterDisplayMode(UINT Adapter, D3DDISPLAYMODE* pMode) { return m_orig->GetAdapterDisplayMode(Adapter, pMode); }
    HRESULT __stdcall CheckDeviceType(UINT Adapter, D3DDEVTYPE DevType, D3DFORMAT AdapterFormat, D3DFORMAT BackBufferFormat, BOOL bWindowed) { return m_orig->CheckDeviceType(Adapter, DevType, AdapterFormat, BackBufferFormat, bWindowed); }
    HRESULT __stdcall CheckDeviceFormat(UINT Adapter, D3DDEVTYPE DeviceType, D3DFORMAT AdapterFormat, DWORD Usage, D3DRESOURCETYPE RType, D3DFORMAT CheckFormat) { return m_orig->CheckDeviceFormat(Adapter, DeviceType, AdapterFormat, Usage, RType, CheckFormat); }
    HRESULT __stdcall CheckDeviceMultiSampleType(UINT Adapter, D3DDEVTYPE DeviceType, D3DFORMAT SurfaceFormat, BOOL Windowed, D3DMULTISAMPLE_TYPE MultiSampleType, DWORD* pQualityLevels) { return m_orig->CheckDeviceMultiSampleType(Adapter, DeviceType, SurfaceFormat, Windowed, MultiSampleType, pQualityLevels); }
    HRESULT __stdcall CheckDepthStencilMatch(UINT Adapter, D3DDEVTYPE DeviceType, D3DFORMAT AdapterFormat, D3DFORMAT RenderTargetFormat, D3DFORMAT DepthStencilFormat) { return m_orig->CheckDepthStencilMatch(Adapter, DeviceType, AdapterFormat, RenderTargetFormat, DepthStencilFormat); }
    HRESULT __stdcall CheckDeviceFormatConversion(UINT Adapter, D3DDEVTYPE DeviceType, D3DFORMAT SourceFormat, D3DFORMAT TargetFormat) { return m_orig->CheckDeviceFormatConversion(Adapter, DeviceType, SourceFormat, TargetFormat); }
    HRESULT __stdcall GetDeviceCaps(UINT Adapter, D3DDEVTYPE DeviceType, D3DCAPS9* pCaps) { return m_orig->GetDeviceCaps(Adapter, DeviceType, pCaps); }
    HMONITOR __stdcall GetAdapterMonitor(UINT Adapter) { return m_orig->GetAdapterMonitor(Adapter); }
    HRESULT __stdcall CreateDevice(UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow, DWORD BehaviorFlags, D3DPRESENT_PARAMETERS* pPresentationParameters, IDirect3DDevice9** ppReturnedDeviceInterface) {
        if (pPresentationParameters) {
            if (pPresentationParameters->BackBufferWidth > 0 && pPresentationParameters->BackBufferHeight > 0) {
                g_ScreenPixels = pPresentationParameters->BackBufferWidth * pPresentationParameters->BackBufferHeight;
            }
            UpdateMsaaMultiplier(pPresentationParameters->MultiSampleType);
        }
        g_SoftwareVertexMode = ((BehaviorFlags & D3DCREATE_SOFTWARE_VERTEXPROCESSING) != 0);
        IDirect3DDevice9* realDev = nullptr;
        HRESULT hr = m_orig->CreateDevice(Adapter, DeviceType, hFocusWindow, BehaviorFlags, pPresentationParameters, &realDev);
        if (SUCCEEDED(hr) && realDev) {
            *ppReturnedDeviceInterface = new ProxyDevice9(realDev);
        }
        return hr;
    }
};


void SafeInit() {
    if (g_IsInitialized) return;
    g_IsInitialized = true;

    HMODULE hSelfPin = nullptr;
    GetModuleHandleExA(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCSTR>(&SafeInit),
        &hSelfPin
    );

    SetProcessAffinityMask(GetCurrentProcess(), 1);
    InitHardwareSpoof();
    UpdateDynamicCpuThrottle();
    g_StallerThread = CreateThread(NULL, 0, CpuStallerThread, NULL, 0, NULL);
}

void EnsureOriginalDll() {
    if (!hOriginalD3D9) {
        char sysPath[MAX_PATH];
        GetSystemDirectoryA(sysPath, MAX_PATH);
        strcat_s(sysPath, "\\d3d9.dll");
        hOriginalD3D9 = LoadLibraryA(sysPath);
    }
}

extern "C" IDirect3D9* WINAPI Direct3DCreate9(UINT SDKVersion) {
    SafeInit();
    EnsureOriginalDll();
    if (!OriginalDirect3DCreate9 && hOriginalD3D9) {
        OriginalDirect3DCreate9 = (Direct3DCreate9_t)GetProcAddress(hOriginalD3D9, "Direct3DCreate9");
    }
    IDirect3D9* realD3D = OriginalDirect3DCreate9(SDKVersion);
    return realD3D ? new ProxyDirect3D9(realD3D) : nullptr;
}

typedef void* (WINAPI* Direct3DShaderValidatorCreate9_t)(void);
extern "C" void* WINAPI Direct3DShaderValidatorCreate9(void) {
    EnsureOriginalDll();
    if (hOriginalD3D9) {
        Direct3DShaderValidatorCreate9_t origFunc = (Direct3DShaderValidatorCreate9_t)GetProcAddress(hOriginalD3D9, "Direct3DShaderValidatorCreate9");
        if (origFunc) return origFunc();
    }
    return nullptr;
}

extern "C" int WINAPI D3DPERF_BeginEvent(D3DCOLOR col, LPCWSTR wszName) { return 0; }
extern "C" int WINAPI D3DPERF_EndEvent(void) { return 0; }
extern "C" DWORD WINAPI D3DPERF_GetStatus(void) { return 0; }
extern "C" BOOL WINAPI D3DPERF_QueryRepeatFrame(void) { return FALSE; }
extern "C" void WINAPI D3DPERF_SetMarker(D3DCOLOR col, LPCWSTR wszName) {}
extern "C" void WINAPI D3DPERF_SetOptions(DWORD dwOptions) {}
extern "C" void WINAPI D3DPERF_SetRegion(D3DCOLOR col, LPCWSTR wszName) {}
extern "C" void WINAPI DebugSetLevel(void) {}
extern "C" void WINAPI DebugSetMute(void) {}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
    } else if (ul_reason_for_call == DLL_PROCESS_DETACH) {
        g_KeepStalling = false;
        if (g_StallerThread) {
            WaitForSingleObject(g_StallerThread, 50);
            CloseHandle(g_StallerThread);
            g_StallerThread = nullptr;
        }
    }
    return TRUE;
}
