# Third-party notices

ScreenReplay uses the following components:

| Component | Used for | License |
|---|---|---|
| .NET runtime | the Windows recorder | MIT |
| C#/WinRT (WinRT.Runtime, Microsoft.Windows.SDK.NET) | Windows APIs from .NET | MIT |
| Microsoft Edge WebView2 (its loader only) | linked into the replay window by Invar's Windows host; the window opens no web view | Microsoft Software License Terms (redistributable) |
| Media Foundation, Windows Graphics Capture, WASAPI | Windows capture, encoding, sound | part of Windows |
| NVIDIA Video Codec SDK header (`native/nvEncodeAPI.h`) | exports through NVENC on NVIDIA graphics | MIT |
| Pion compiler & runtime (`AFK-surf/pion`) | the replay window | MIT |
| Invar (`AFK-surf/invar`) | the replay window's GPU UI framework | MIT |
| PermissionFlow (`mac/vendor/PermissionFlow`) | macOS Screen Recording / Microphone permission onboarding | MIT |
| Vortice.Windows (Vortice.DirectX, .DXGI, .Direct3D11, .MediaFoundation), Vortice.Mathematics | the recorder's Direct3D 11 and Media Foundation calls | MIT |
| SharpGen.Runtime, SharpGen.Runtime.COM | COM calls under Vortice.Windows | MIT |
