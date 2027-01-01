#pragma once

// The methods of the IDirect3D9 interfaces in the order of their virtual tables: X(name, stack words with the object
// pointer, kind), where kind is value, nothing or real (a float, returned in ST(0)).

#define PIRATES_IDirect3D9_METHODS(X) \
    X(QueryInterface, 3, value) \
    X(AddRef, 1, value) \
    X(Release, 1, value) \
    X(RegisterSoftwareDevice, 2, value) \
    X(GetAdapterCount, 1, value) \
    X(GetAdapterIdentifier, 4, value) \
    X(GetAdapterModeCount, 3, value) \
    X(EnumAdapterModes, 5, value) \
    X(GetAdapterDisplayMode, 3, value) \
    X(CheckDeviceType, 6, value) \
    X(CheckDeviceFormat, 7, value) \
    X(CheckDeviceMultiSampleType, 7, value) \
    X(CheckDepthStencilMatch, 6, value) \
    X(CheckDeviceFormatConversion, 5, value) \
    X(GetDeviceCaps, 4, value) \
    X(GetAdapterMonitor, 2, value) \
    X(CreateDevice, 7, value)

#define PIRATES_IDirect3DDevice9_METHODS(X) \
    X(QueryInterface, 3, value) \
    X(AddRef, 1, value) \
    X(Release, 1, value) \
    X(TestCooperativeLevel, 1, value) \
    X(GetAvailableTextureMem, 1, value) \
    X(EvictManagedResources, 1, value) \
    X(GetDirect3D, 2, value) \
    X(GetDeviceCaps, 2, value) \
    X(GetDisplayMode, 3, value) \
    X(GetCreationParameters, 2, value) \
    X(SetCursorProperties, 4, value) \
    X(SetCursorPosition, 4, nothing) \
    X(ShowCursor, 2, value) \
    X(CreateAdditionalSwapChain, 3, value) \
    X(GetSwapChain, 3, value) \
    X(GetNumberOfSwapChains, 1, value) \
    X(Reset, 2, value) \
    X(Present, 5, value) \
    X(GetBackBuffer, 5, value) \
    X(GetRasterStatus, 3, value) \
    X(SetDialogBoxMode, 2, value) \
    X(SetGammaRamp, 4, nothing) \
    X(GetGammaRamp, 3, nothing) \
    X(CreateTexture, 9, value) \
    X(CreateVolumeTexture, 10, value) \
    X(CreateCubeTexture, 8, value) \
    X(CreateVertexBuffer, 7, value) \
    X(CreateIndexBuffer, 7, value) \
    X(CreateRenderTarget, 9, value) \
    X(CreateDepthStencilSurface, 9, value) \
    X(UpdateSurface, 5, value) \
    X(UpdateTexture, 3, value) \
    X(GetRenderTargetData, 3, value) \
    X(GetFrontBufferData, 3, value) \
    X(StretchRect, 6, value) \
    X(ColorFill, 4, value) \
    X(CreateOffscreenPlainSurface, 7, value) \
    X(SetRenderTarget, 3, value) \
    X(GetRenderTarget, 3, value) \
    X(SetDepthStencilSurface, 2, value) \
    X(GetDepthStencilSurface, 2, value) \
    X(BeginScene, 1, value) \
    X(EndScene, 1, value) \
    X(Clear, 7, value) \
    X(SetTransform, 3, value) \
    X(GetTransform, 3, value) \
    X(MultiplyTransform, 3, value) \
    X(SetViewport, 2, value) \
    X(GetViewport, 2, value) \
    X(SetMaterial, 2, value) \
    X(GetMaterial, 2, value) \
    X(SetLight, 3, value) \
    X(GetLight, 3, value) \
    X(LightEnable, 3, value) \
    X(GetLightEnable, 3, value) \
    X(SetClipPlane, 3, value) \
    X(GetClipPlane, 3, value) \
    X(SetRenderState, 3, value) \
    X(GetRenderState, 3, value) \
    X(CreateStateBlock, 3, value) \
    X(BeginStateBlock, 1, value) \
    X(EndStateBlock, 2, value) \
    X(SetClipStatus, 2, value) \
    X(GetClipStatus, 2, value) \
    X(GetTexture, 3, value) \
    X(SetTexture, 3, value) \
    X(GetTextureStageState, 4, value) \
    X(SetTextureStageState, 4, value) \
    X(GetSamplerState, 4, value) \
    X(SetSamplerState, 4, value) \
    X(ValidateDevice, 2, value) \
    X(SetPaletteEntries, 3, value) \
    X(GetPaletteEntries, 3, value) \
    X(SetCurrentTexturePalette, 2, value) \
    X(GetCurrentTexturePalette, 2, value) \
    X(SetScissorRect, 2, value) \
    X(GetScissorRect, 2, value) \
    X(SetSoftwareVertexProcessing, 2, value) \
    X(GetSoftwareVertexProcessing, 1, value) \
    X(SetNPatchMode, 2, value) \
    X(GetNPatchMode, 1, real) \
    X(DrawPrimitive, 4, value) \
    X(DrawIndexedPrimitive, 7, value) \
    X(DrawPrimitiveUP, 5, value) \
    X(DrawIndexedPrimitiveUP, 9, value) \
    X(ProcessVertices, 7, value) \
    X(CreateVertexDeclaration, 3, value) \
    X(SetVertexDeclaration, 2, value) \
    X(GetVertexDeclaration, 2, value) \
    X(SetFVF, 2, value) \
    X(GetFVF, 2, value) \
    X(CreateVertexShader, 3, value) \
    X(SetVertexShader, 2, value) \
    X(GetVertexShader, 2, value) \
    X(SetVertexShaderConstantF, 4, value) \
    X(GetVertexShaderConstantF, 4, value) \
    X(SetVertexShaderConstantI, 4, value) \
    X(GetVertexShaderConstantI, 4, value) \
    X(SetVertexShaderConstantB, 4, value) \
    X(GetVertexShaderConstantB, 4, value) \
    X(SetStreamSource, 5, value) \
    X(GetStreamSource, 5, value) \
    X(SetStreamSourceFreq, 3, value) \
    X(GetStreamSourceFreq, 3, value) \
    X(SetIndices, 2, value) \
    X(GetIndices, 2, value) \
    X(CreatePixelShader, 3, value) \
    X(SetPixelShader, 2, value) \
    X(GetPixelShader, 2, value) \
    X(SetPixelShaderConstantF, 4, value) \
    X(GetPixelShaderConstantF, 4, value) \
    X(SetPixelShaderConstantI, 4, value) \
    X(GetPixelShaderConstantI, 4, value) \
    X(SetPixelShaderConstantB, 4, value) \
    X(GetPixelShaderConstantB, 4, value) \
    X(DrawRectPatch, 4, value) \
    X(DrawTriPatch, 4, value) \
    X(DeletePatch, 2, value) \
    X(CreateQuery, 3, value)

#define PIRATES_IDirect3DSurface9_METHODS(X) \
    X(QueryInterface, 3, value) \
    X(AddRef, 1, value) \
    X(Release, 1, value) \
    X(GetDevice, 2, value) \
    X(SetPrivateData, 5, value) \
    X(GetPrivateData, 4, value) \
    X(FreePrivateData, 2, value) \
    X(SetPriority, 2, value) \
    X(GetPriority, 1, value) \
    X(PreLoad, 1, nothing) \
    X(GetType, 1, value) \
    X(GetContainer, 3, value) \
    X(GetDesc, 2, value) \
    X(LockRect, 4, value) \
    X(UnlockRect, 1, value) \
    X(GetDC, 2, value) \
    X(ReleaseDC, 2, value)

#define PIRATES_IDirect3DTexture9_METHODS(X) \
    X(QueryInterface, 3, value) \
    X(AddRef, 1, value) \
    X(Release, 1, value) \
    X(GetDevice, 2, value) \
    X(SetPrivateData, 5, value) \
    X(GetPrivateData, 4, value) \
    X(FreePrivateData, 2, value) \
    X(SetPriority, 2, value) \
    X(GetPriority, 1, value) \
    X(PreLoad, 1, nothing) \
    X(GetType, 1, value) \
    X(SetLOD, 2, value) \
    X(GetLOD, 1, value) \
    X(GetLevelCount, 1, value) \
    X(SetAutoGenFilterType, 2, value) \
    X(GetAutoGenFilterType, 1, value) \
    X(GenerateMipSubLevels, 1, nothing) \
    X(GetLevelDesc, 3, value) \
    X(GetSurfaceLevel, 3, value) \
    X(LockRect, 5, value) \
    X(UnlockRect, 2, value) \
    X(AddDirtyRect, 2, value)

#define PIRATES_IDirect3DVertexBuffer9_METHODS(X) \
    X(QueryInterface, 3, value) \
    X(AddRef, 1, value) \
    X(Release, 1, value) \
    X(GetDevice, 2, value) \
    X(SetPrivateData, 5, value) \
    X(GetPrivateData, 4, value) \
    X(FreePrivateData, 2, value) \
    X(SetPriority, 2, value) \
    X(GetPriority, 1, value) \
    X(PreLoad, 1, nothing) \
    X(GetType, 1, value) \
    X(Lock, 5, value) \
    X(Unlock, 1, value) \
    X(GetDesc, 2, value)

#define PIRATES_IDirect3DVertexDeclaration9_METHODS(X) \
    X(QueryInterface, 3, value) \
    X(AddRef, 1, value) \
    X(Release, 1, value) \
    X(GetDevice, 2, value) \
    X(GetDeclaration, 3, value)

#define PIRATES_IDirect3DIndexBuffer9_METHODS(X) \
    X(QueryInterface, 3, value) \
    X(AddRef, 1, value) \
    X(Release, 1, value) \
    X(GetDevice, 2, value) \
    X(SetPrivateData, 5, value) \
    X(GetPrivateData, 4, value) \
    X(FreePrivateData, 2, value) \
    X(SetPriority, 2, value) \
    X(GetPriority, 1, value) \
    X(PreLoad, 1, nothing) \
    X(GetType, 1, value) \
    X(Lock, 5, value) \
    X(Unlock, 1, value) \
    X(GetDesc, 2, value)

#define PIRATES_IDirect3DCubeTexture9_METHODS(X) \
    X(QueryInterface, 3, value) \
    X(AddRef, 1, value) \
    X(Release, 1, value) \
    X(GetDevice, 2, value) \
    X(SetPrivateData, 5, value) \
    X(GetPrivateData, 4, value) \
    X(FreePrivateData, 2, value) \
    X(SetPriority, 2, value) \
    X(GetPriority, 1, value) \
    X(PreLoad, 1, nothing) \
    X(GetType, 1, value) \
    X(SetLOD, 2, value) \
    X(GetLOD, 1, value) \
    X(GetLevelCount, 1, value) \
    X(SetAutoGenFilterType, 2, value) \
    X(GetAutoGenFilterType, 1, value) \
    X(GenerateMipSubLevels, 1, nothing) \
    X(GetLevelDesc, 3, value) \
    X(GetCubeMapSurface, 4, value) \
    X(LockRect, 6, value) \
    X(UnlockRect, 3, value) \
    X(AddDirtyRect, 3, value)

#define PIRATES_IDirect3DVolumeTexture9_METHODS(X) \
    X(QueryInterface, 3, value) \
    X(AddRef, 1, value) \
    X(Release, 1, value) \
    X(GetDevice, 2, value) \
    X(SetPrivateData, 5, value) \
    X(GetPrivateData, 4, value) \
    X(FreePrivateData, 2, value) \
    X(SetPriority, 2, value) \
    X(GetPriority, 1, value) \
    X(PreLoad, 1, nothing) \
    X(GetType, 1, value) \
    X(SetLOD, 2, value) \
    X(GetLOD, 1, value) \
    X(GetLevelCount, 1, value) \
    X(SetAutoGenFilterType, 2, value) \
    X(GetAutoGenFilterType, 1, value) \
    X(GenerateMipSubLevels, 1, nothing) \
    X(GetLevelDesc, 3, value) \
    X(GetVolumeLevel, 3, value) \
    X(LockBox, 5, value) \
    X(UnlockBox, 2, value) \
    X(AddDirtyBox, 2, value)

#define PIRATES_IDirect3DVolume9_METHODS(X) \
    X(QueryInterface, 3, value) \
    X(AddRef, 1, value) \
    X(Release, 1, value) \
    X(GetDevice, 2, value) \
    X(SetPrivateData, 5, value) \
    X(GetPrivateData, 4, value) \
    X(FreePrivateData, 2, value) \
    X(GetContainer, 3, value) \
    X(GetDesc, 2, value) \
    X(LockBox, 4, value) \
    X(UnlockBox, 1, value)

#define PIRATES_IDirect3DQuery9_METHODS(X) \
    X(QueryInterface, 3, value) \
    X(AddRef, 1, value) \
    X(Release, 1, value) \
    X(GetDevice, 2, value) \
    X(GetType, 1, value) \
    X(GetDataSize, 1, value) \
    X(Issue, 2, value) \
    X(GetData, 4, value)

#define PIRATES_IDirect3DStateBlock9_METHODS(X) \
    X(QueryInterface, 3, value) \
    X(AddRef, 1, value) \
    X(Release, 1, value) \
    X(GetDevice, 2, value) \
    X(Capture, 1, value) \
    X(Apply, 1, value)

#define PIRATES_IDirect3DVertexShader9_METHODS(X) \
    X(QueryInterface, 3, value) \
    X(AddRef, 1, value) \
    X(Release, 1, value) \
    X(GetDevice, 2, value) \
    X(GetFunction, 3, value)

#define PIRATES_IDirect3DPixelShader9_METHODS(X) \
    X(QueryInterface, 3, value) \
    X(AddRef, 1, value) \
    X(Release, 1, value) \
    X(GetDevice, 2, value) \
    X(GetFunction, 3, value)

#define PIRATES_IDirect3DSwapChain9_METHODS(X) \
    X(QueryInterface, 3, value) \
    X(AddRef, 1, value) \
    X(Release, 1, value) \
    X(Present, 6, value) \
    X(GetFrontBufferData, 2, value) \
    X(GetBackBuffer, 4, value) \
    X(GetRasterStatus, 2, value) \
    X(GetDisplayMode, 2, value) \
    X(GetDevice, 2, value) \
    X(GetPresentParameters, 2, value)

// IDirect3DResource9 is the common start of the surfaces, textures and buffers.
#define PIRATES_IDirect3DResource9_METHODS(X) \
    X(QueryInterface, 3, value) \
    X(AddRef, 1, value) \
    X(Release, 1, value) \
    X(GetDevice, 2, value) \
    X(SetPrivateData, 5, value) \
    X(GetPrivateData, 4, value) \
    X(FreePrivateData, 2, value) \
    X(SetPriority, 2, value) \
    X(GetPriority, 1, value) \
    X(PreLoad, 1, nothing) \
    X(GetType, 1, value)
