// Dear ImGui: standalone example application for Windows API + DirectX 11
// with OpenCV camera feed displayed as an ImGui::Image texture.

#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"
#include <d3d11.h>
#include <tchar.h>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/highgui.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/core/utils/logger.hpp>
#include <string>
#include <iostream>

// ─────────────────────────────────────────────────────────────────────────────
//  DX11 swap-chain / device globals
// ─────────────────────────────────────────────────────────────────────────────
static ID3D11Device* g_pd3dDevice = nullptr;
static ID3D11DeviceContext* g_pd3dDeviceContext = nullptr;
static IDXGISwapChain* g_pSwapChain = nullptr;
static bool                     g_SwapChainOccluded = false;
static UINT                     g_ResizeWidth = 0;
static UINT                     g_ResizeHeight = 0;
static ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;

// ─────────────────────────────────────────────────────────────────────────────
//  Camera texture globals
// ─────────────────────────────────────────────────────────────────────────────
static ID3D11Texture2D* g_cameraTexture = nullptr;
static ID3D11ShaderResourceView* g_cameraTextureSRV = nullptr;
static int                        g_camW = 0;
static int                        g_camH = 0;

// ─────────────────────────────────────────────────────────────────────────────
//  Forward declarations
// ─────────────────────────────────────────────────────────────────────────────
bool    CreateDeviceD3D(HWND hWnd);
void    CleanupDeviceD3D();
void    CreateRenderTarget();
void    CleanupRenderTarget();
LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// ─────────────────────────────────────────────────────────────────────────────
//  Camera texture helpers
// ─────────────────────────────────────────────────────────────────────────────

// Call once (or whenever the frame dimensions change) to allocate the DX11
// texture and its shader-resource view.
bool CreateCameraTexture(int width, int height)
{
    // Release previous resources if they exist (e.g. camera resolution changed)
    if (g_cameraTextureSRV) { g_cameraTextureSRV->Release(); g_cameraTextureSRV = nullptr; }
    if (g_cameraTexture) { g_cameraTexture->Release();    g_cameraTexture = nullptr; }

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = (UINT)width;
    desc.Height = (UINT)height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; // OpenCV BGR → converted to RGBA
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DYNAMIC;          // CPU writes every frame
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    if (FAILED(g_pd3dDevice->CreateTexture2D(&desc, nullptr, &g_cameraTexture)))
    {
        std::cerr << "[camera] Failed to create ID3D11Texture2D\n";
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = desc.Format;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    srvDesc.Texture2D.MostDetailedMip = 0;

    if (FAILED(g_pd3dDevice->CreateShaderResourceView(g_cameraTexture, &srvDesc, &g_cameraTextureSRV)))
    {
        std::cerr << "[camera] Failed to create ID3D11ShaderResourceView\n";
        return false;
    }

    g_camW = width;
    g_camH = height;
    return true;
}

// Call every frame with the latest cv::Mat to push pixel data to the GPU.
void UpdateCameraTexture(const cv::Mat& frame)
{
    if (frame.empty() || !g_cameraTexture)
        return;

    // OpenCV stores frames as BGR; DirectX expects RGBA.
    cv::Mat rgba;
    cv::cvtColor(frame, rgba, cv::COLOR_BGR2RGBA);

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (SUCCEEDED(g_pd3dDeviceContext->Map(g_cameraTexture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
    {
        const uint8_t* src = rgba.data;
        uint8_t* dst = static_cast<uint8_t*>(mapped.pData);

        // Copy row-by-row: GPU row stride (RowPitch) may differ from width*4
        for (int y = 0; y < rgba.rows; ++y)
            memcpy(dst + (size_t)y * mapped.RowPitch,
                src + (size_t)y * rgba.cols * 4,
                (size_t)rgba.cols * 4);

        g_pd3dDeviceContext->Unmap(g_cameraTexture, 0);
    }
}

// Release camera texture resources (call before ImGui/DX11 shutdown).
void CleanupCameraTexture()
{
    if (g_cameraTextureSRV) { g_cameraTextureSRV->Release(); g_cameraTextureSRV = nullptr; }
    if (g_cameraTexture) { g_cameraTexture->Release();    g_cameraTexture = nullptr; }
}

// ─────────────────────────────────────────────────────────────────────────────
//  main
// ─────────────────────────────────────────────────────────────────────────────
int main(int, char**)
{
    cv::utils::logging::setLogLevel(cv::utils::logging::LOG_LEVEL_ERROR);

    // Make process DPI aware and obtain main monitor scale
    ImGui_ImplWin32_EnableDpiAwareness();
    float main_scale = ImGui_ImplWin32_GetDpiScaleForMonitor(
        ::MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY));

    // Create application window
    WNDCLASSEXW wc = {
        sizeof(wc), CS_CLASSDC, WndProc, 0L, 0L,
        GetModuleHandle(nullptr), nullptr, nullptr, nullptr, nullptr,
        L"ImGui Example", nullptr
    };
    ::RegisterClassExW(&wc);
    HWND hwnd = ::CreateWindowW(
        wc.lpszClassName, L"Dear ImGui DirectX11 + OpenCV Camera",
        WS_OVERLAPPEDWINDOW, 100, 100,
        (int)(1280 * main_scale), (int)(800 * main_scale),
        nullptr, nullptr, wc.hInstance, nullptr);

    // Initialize Direct3D
    if (!CreateDeviceD3D(hwnd))
    {
        CleanupDeviceD3D();
        ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    ::ShowWindow(hwnd, SW_SHOWDEFAULT);
    ::UpdateWindow(hwnd);

    // Setup Dear ImGui context
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO(); (void)io;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;

    ImGui::StyleColorsDark();

    ImGuiStyle& style = ImGui::GetStyle();
    style.ScaleAllSizes(main_scale);
    style.FontScaleDpi = main_scale;

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    // ── Open camera ──────────────────────────────────────────────────────────
    cv::VideoCapture cap(0);
    if (!cap.isOpened())
        std::cerr << "[camera] Could not open capture device 0\n";

    cv::Mat frame;
    cv::Mat frame_thermal;

    // ── App state ─────────────────────────────────────────────────────────────
    bool    show_demo_window = false;
    bool    rgb_or_thermal = true; // true=rgb , starting with rgb
    bool    show_another_window = false;
    ImVec4  clear_color = ImVec4(0.45f, 0.55f, 0.60f, 1.00f);
    std::string button_name;
    // ── Main loop ─────────────────────────────────────────────────────────────
    bool done = false;
    while (!done)
    {
        // ── Capture new camera frame ─────────────────────────────────────────
        if (cap.isOpened())
        {
            cap.read(frame);

            if (!frame.empty())
            {
                // (Re)create texture when dimensions are first seen or change
                if (frame.cols != g_camW || frame.rows != g_camH)
                    CreateCameraTexture(frame.cols, frame.rows);
                if (rgb_or_thermal == true) {
                    UpdateCameraTexture(frame);
                }
                else {
                    cv::applyColorMap(frame, frame_thermal, cv::COLORMAP_JET);

                    UpdateCameraTexture(frame_thermal);
                }
            }
        }

        // ── Win32 message pump ───────────────────────────────────────────────
        MSG msg;
        while (::PeekMessage(&msg, nullptr, 0U, 0U, PM_REMOVE))
        {
            ::TranslateMessage(&msg);
            ::DispatchMessage(&msg);
            if (msg.message == WM_QUIT)
                done = true;
        }
        if (done) break;

        // Handle window being minimized / screen locked
        if (g_SwapChainOccluded &&
            g_pSwapChain->Present(0, DXGI_PRESENT_TEST) == DXGI_STATUS_OCCLUDED)
        {
            ::Sleep(10);
            continue;
        }
        g_SwapChainOccluded = false;

        // Handle window resize
        if (g_ResizeWidth != 0 && g_ResizeHeight != 0)
        {
            CleanupRenderTarget();
            g_pSwapChain->ResizeBuffers(0, g_ResizeWidth, g_ResizeHeight,
                DXGI_FORMAT_UNKNOWN, 0);
            g_ResizeWidth = g_ResizeHeight = 0;
            CreateRenderTarget();
        }

        // ── Begin ImGui frame ────────────────────────────────────────────────
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        // ── Camera feed window ───────────────────────────────────────────────
        {
            ImGui::Begin("Camera Feed");

            if (g_cameraTextureSRV)
            {
                // Display the live camera frame.
                // Casting SRV pointer to ImTextureID is the standard DX11 pattern.
                ImGui::Image(
                    (ImTextureID)(void*)g_cameraTextureSRV,
                    ImVec2((float)g_camW, (float)g_camH));
                

            }
            else
            {
                ImGui::TextDisabled("No camera frame available.");
            }

            ImGui::End();
        }
        {
            ImGui::Begin("Controls");
            if (rgb_or_thermal == true) {
                button_name = "Switch to Thermal Camera Feed";
            }
            else {
                button_name = "Switch to RGB Camera Feed";
            }
            if (ImGui::Button(button_name.data())) {
                rgb_or_thermal = !rgb_or_thermal;
            }
            ImGui::End();
        }


        // ── Render ───────────────────────────────────────────────────────────
        ImGui::Render();

        const float cc[4] = {
            clear_color.x * clear_color.w,
            clear_color.y * clear_color.w,
            clear_color.z * clear_color.w,
            clear_color.w
        };
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, cc);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        HRESULT hr = g_pSwapChain->Present(1, 0); // vsync on
        g_SwapChainOccluded = (hr == DXGI_STATUS_OCCLUDED);
    }

    // ── Cleanup ───────────────────────────────────────────────────────────────
    CleanupCameraTexture();         // ← release camera SRV/texture first

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    CleanupDeviceD3D();
    ::DestroyWindow(hwnd);
    ::UnregisterClassW(wc.lpszClassName, wc.hInstance);

    return 0;
}

// ─────────────────────────────────────────────────────────────────────────────
//  DX11 helper functions
// ─────────────────────────────────────────────────────────────────────────────

bool CreateDeviceD3D(HWND hWnd)
{
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = 0;
    sd.BufferDesc.Height = 0;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    UINT createDeviceFlags = 0;
    D3D_FEATURE_LEVEL featureLevel;
    const D3D_FEATURE_LEVEL featureLevelArray[2] = {
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_0,
    };

    HRESULT res = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        createDeviceFlags, featureLevelArray, 2, D3D11_SDK_VERSION,
        &sd, &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);

    if (res == DXGI_ERROR_UNSUPPORTED)
        res = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
            createDeviceFlags, featureLevelArray, 2, D3D11_SDK_VERSION,
            &sd, &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);

    if (res != S_OK)
        return false;

    CreateRenderTarget();
    return true;
}

void CleanupDeviceD3D()
{
    CleanupRenderTarget();
    if (g_pSwapChain) { g_pSwapChain->Release();        g_pSwapChain = nullptr; }
    if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice) { g_pd3dDevice->Release();        g_pd3dDevice = nullptr; }
}

void CreateRenderTarget()
{
    ID3D11Texture2D* pBackBuffer = nullptr;
    g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer));
    g_pd3dDevice->CreateRenderTargetView(pBackBuffer, nullptr, &g_mainRenderTargetView);
    pBackBuffer->Release();
}

void CleanupRenderTarget()
{
    if (g_mainRenderTargetView)
    {
        g_mainRenderTargetView->Release();
        g_mainRenderTargetView = nullptr;
    }
}

// ─────────────────────────────────────────────────────────────────────────────
//  Win32 message handler
// ─────────────────────────────────────────────────────────────────────────────
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
        return true;

    switch (msg)
    {
    case WM_SIZE:
        if (wParam == SIZE_MINIMIZED) return 0;
        g_ResizeWidth = (UINT)LOWORD(lParam);
        g_ResizeHeight = (UINT)HIWORD(lParam);
        return 0;
    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) return 0; // disable ALT menu
        break;
    case WM_DESTROY:
        ::PostQuitMessage(0);
        return 0;
    }
    return ::DefWindowProcW(hWnd, msg, wParam, lParam);
}
