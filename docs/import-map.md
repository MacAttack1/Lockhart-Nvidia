# Import map

Generated from `game_scarlett_master.exe` (build timestamp 0x6AF783D4) by `tools/gen_import_map.py`.

- **587** imported functions across **68** DLLs
- **477** load straight from Windows (56 DLLs)
- **110** are Xbox-only and go through Lockhart shims — **87 implemented**

## Xbox-only DLLs

| Area | Xbox DLL | Source | Done | Plan |
|---|---|---|---|---|
| Audio | `AcpHal.dll` | `shims/lh_acphal` | 9/9 | Required at startup (failure asserts). Next: emulate audio-processor heap + shape contexts |
| Audio | `chad.dll` | `shims/lh_chad` | 5/5 | Next: software DSP |
| Audio | `xapu.dll` | `shims/lh_xapu` | 5/5 | Required at startup (XApuConnect). Next: software command queue |
| Graphics | `d3d12_xs.dll` | `shims/lh_d3d12_xs` | 3/3 | Entry points done; the device is a probe that logs the methods the game needs. Next: real device over PC D3D12, shader translation + cache |
| Input | `GameInput.dll` | `shims/lh_gameinput` | 1/1 | Forward to the PC GameInput runtime |
| Memory | `xmem.dll` | `shims/lh_xmem` | 12/12 | Emulate physical-page allocation on VirtualAlloc; budget for 6 GB VRAM |
| Online | `libHttpClient.GDK.dll` | `shims/lh_httpclient` | 38/38 | Offline: every request fails cleanly |
| Ray tracing | `XboxBvhBuilder.dll` | `shims/lh_xboxbvh` | 7/7 | Disabled on laptop profile; no-op builds |
| Storage | `XCRDAPI.dll` | `shims/lh_xcrdapi` | 1/1 | Factory is a probe (staging-size call accepted). Next: queues/files over Win32 async IO and converted data |
| Textures | `xg_xs.dll` | `shims/lh_xg_xs` | 2/2 | Xbox texture tiling info; textures are pre-converted so mostly linear layouts |
| Upscaling | `amd_fidelityfx_loader_xbox.dll` | `shims/lh_ffx` | 4/4 | Reports no upscaler (documented ffx-api answer). Next: forward to AMD PC FidelityFX DLL |
| Video | `Bink2Scarlett.dll` | `shims/lh_bink` | 0/23 | Soft stubs: every call returns 0 (no video), logged once |

## Xbox functions

### `AcpHal.dll` (`shims/lh_acphal`)
- [x] `AcpHalAllocateShapeContexts`
- [x] `AcpHalCreate`
- [x] `AcpHalReleaseShapeContexts`
- [x] `ApuAlloc`
- [x] `ApuCreateHeap`
- [x] `ApuFree`
- [x] `ApuIsVirtualAddressValid`
- [x] `ApuMapApuAddress`
- [x] `ApuMapVirtualAddress`

### `chad.dll` (`shims/lh_chad`)
- [x] `XDspActivate`
- [x] `XDspConnectWithMaximumStreamLimit`
- [x] `XDspDeactivate`
- [x] `XDspDisconnect`
- [x] `XDspSubmitCommand`

### `xapu.dll` (`shims/lh_xapu`)
- [x] `XApuConnect`
- [x] `XApuDequeueResult`
- [x] `XApuDisconnect`
- [x] `XApuEnqueueCommand`
- [x] `XApuGetResultCount`

### `d3d12_xs.dll` (`shims/lh_d3d12_xs`)
- [x] `D3D12ConfigureVirtualMemoryX`
- [x] `D3D12SerializeVersionedRootSignature`
- [x] `D3D12XboxCreateDevice`

### `GameInput.dll` (`shims/lh_gameinput`)
- [x] `#1`

### `xmem.dll` (`shims/lh_xmem`)
- [x] `XMemAlloc`
- [x] `XMemAllocDefault`
- [x] `XMemAllocatePhysicalPages`
- [x] `XMemFree`
- [x] `XMemFreeDefault`
- [x] `XMemFreePhysicalPages`
- [x] `XMemGetWorkingSetStatistics`
- [x] `XMemIsToolsMemAvailable`
- [x] `XMemMapPhysicalPages`
- [x] `XMemMapPhysicalPagesScatter`
- [x] `XMemTransferMemory`
- [x] `XMemVirtualAlloc`

### `libHttpClient.GDK.dll` (`shims/lh_httpclient`)
- [x] `HCCleanupAsync`
- [x] `HCHttpCallCloseHandle`
- [x] `HCHttpCallCreate`
- [x] `HCHttpCallDuplicateHandle`
- [x] `HCHttpCallGetRequestUrl`
- [x] `HCHttpCallPerformAsync`
- [x] `HCHttpCallRequestGetHeaderAtIndex`
- [x] `HCHttpCallRequestGetNumHeaders`
- [x] `HCHttpCallRequestGetRequestBodyBytes`
- [x] `HCHttpCallRequestGetRetryAllowed`
- [x] `HCHttpCallRequestGetRetryCacheId`
- [x] `HCHttpCallRequestGetRetryDelay`
- [x] `HCHttpCallRequestGetTimeout`
- [x] `HCHttpCallRequestGetTimeoutWindow`
- [x] `HCHttpCallRequestGetUrl`
- [x] `HCHttpCallRequestSetHeader`
- [x] `HCHttpCallRequestSetRequestBodyBytes`
- [x] `HCHttpCallRequestSetRequestBodyString`
- [x] `HCHttpCallRequestSetRetryAllowed`
- [x] `HCHttpCallRequestSetRetryCacheId`
- [x] `HCHttpCallRequestSetRetryDelay`
- [x] `HCHttpCallRequestSetTimeout`
- [x] `HCHttpCallRequestSetTimeoutWindow`
- [x] `HCHttpCallRequestSetUrl`
- [x] `HCHttpCallResponseGetHeader`
- [x] `HCHttpCallResponseGetHeaderAtIndex`
- [x] `HCHttpCallResponseGetNetworkErrorCode`
- [x] `HCHttpCallResponseGetNumHeaders`
- [x] `HCHttpCallResponseGetPlatformNetworkErrorMessage`
- [x] `HCHttpCallResponseGetResponseBodyBytes`
- [x] `HCHttpCallResponseGetResponseBodyBytesSize`
- [x] `HCHttpCallResponseGetResponseString`
- [x] `HCHttpCallResponseGetStatusCode`
- [x] `HCHttpCallSetTracing`
- [x] `HCInitialize`
- [x] `HCSettingsGetTraceLevel`
- [x] `HCTraceImplMessage`
- [x] `HCTraceSetEtwEnabled`

### `XboxBvhBuilder.dll` (`shims/lh_xboxbvh`)
- [x] `??0XboxBvhBuilder@@QEAA@PEAUID3D12Device11@@_N@Z`
- [x] `??1XboxBvhBuilder@@QEAA@XZ`
- [x] `?BuildRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList6@@IPEBUD3D12XBOX_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_BATCHED_DESC2@@@Z`
- [x] `?CopyRaytracingAccelerationStructure@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@_K1W4D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE@@@Z`
- [x] `?GetRaytracingAccelerationStructurePrebuildInfo@XboxBvhBuilder@@QEAAXPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS@@PEBUD3D12XBOX_XDXR_STREAM_DESC@@PEAUD3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO@@@Z`
- [x] `?RehydrateRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAJPEAUID3D12GraphicsCommandList8@@IPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@PEB_K@Z`
- [x] `?Set64BitMortonCodes@XboxBvhBuilder@@QEAAX_N@Z`

### `XCRDAPI.dll` (`shims/lh_xcrdapi`)
- [x] `DStorageGetFactory`

### `xg_xs.dll` (`shims/lh_xg_xs`)
- [x] `XGCreateTextureComputer`
- [x] `XGSuggestSwizzleMode`

### `amd_fidelityfx_loader_xbox.dll` (`shims/lh_ffx`)
- [x] `ffxCreateContext`
- [x] `ffxDestroyContext`
- [x] `ffxDispatch`
- [x] `ffxQuery`

### `Bink2Scarlett.dll` (`shims/lh_bink`)
- [ ] `BinkClose`
- [ ] `BinkDoFrame`
- [ ] `BinkDoFrameAsyncMulti`
- [ ] `BinkDoFrameAsyncWait`
- [ ] `BinkFreeGlobals`
- [ ] `BinkGetFrameBuffersInfo`
- [ ] `BinkGetKeyFrame`
- [ ] `BinkGetPlatformInfo`
- [ ] `BinkGoto`
- [ ] `BinkNextFrame`
- [ ] `BinkOpenWithOptions`
- [ ] `BinkPause`
- [ ] `BinkRegisterFrameBuffers`
- [ ] `BinkRequestStopAsyncThreadsMulti`
- [ ] `BinkSetMemory`
- [ ] `BinkSetOSFileCallbacks`
- [ ] `BinkSetSoundSystem`
- [ ] `BinkSetVolume`
- [ ] `BinkSetWillLoop`
- [ ] `BinkShouldSkip`
- [ ] `BinkStartAsyncThread`
- [ ] `BinkWait`
- [ ] `BinkWaitStopAsyncThreadsMulti`

## Loaded from Windows

| DLL | Functions |
|---|---|
| `api-ms-win-core-processthreads-l1-1-2.dll` | 1 |
| `api-ms-win-core-processthreads-l1-1-0.dll` | 12 |
| `api-ms-win-core-libraryloader-l1-2-0.dll` | 8 |
| `api-ms-win-core-profile-l1-1-0.dll` | 2 |
| `MSVCP140.dll` | 113 |
| `api-ms-win-core-file-l1-1-0.dll` | 22 |
| `api-ms-win-core-localization-l1-2-3.dll` | 1 |
| `api-ms-win-core-errorhandling-l1-1-0.dll` | 3 |
| `api-ms-win-core-handle-l1-1-0.dll` | 1 |
| `api-ms-win-core-processenvironment-l1-1-0.dll` | 1 |
| `api-ms-win-core-memory-l1-1-0.dll` | 3 |
| `api-ms-win-core-localization-l1-2-0.dll` | 3 |
| `api-ms-win-core-synch-l1-1-0.dll` | 17 |
| `api-ms-win-core-psm-appnotify-l1-1-0.dll` | 2 |
| `api-ms-win-core-psm-appnotify-l1-1-1.dll` | 2 |
| `api-ms-win-core-processthreads-l1-1-1.dll` | 2 |
| `api-ms-win-core-processtopology-l1-1-0.dll` | 2 |
| `api-ms-win-core-synch-l1-2-0.dll` | 1 |
| `api-ms-win-core-sysinfo-l1-1-0.dll` | 6 |
| `api-ms-win-core-debug-l1-1-0.dll` | 2 |
| `api-ms-win-core-windowserrorreporting-l1-1-0.dll` | 1 |
| `ADVAPI32.dll` | 3 |
| `ext-ms-win-rtcore-ntuser-window-ansi-l1-1-0.dll` | 3 |
| `ext-ms-win-rtcore-ntuser-window-l1-1-0.dll` | 1 |
| `ext-ms-win-rtcore-ntuser-message-ansi-l1-1-0.dll` | 2 |
| `ext-ms-win-rtcore-ntuser-message-l1-1-0.dll` | 1 |
| `WS2_32.dll` | 25 |
| `api-ms-win-core-string-l1-1-0.dll` | 2 |
| `api-ms-win-core-file-l2-1-0.dll` | 1 |
| `api-ms-win-core-timezone-l1-1-0.dll` | 2 |
| `api-ms-win-core-sysinfo-l1-2-0.dll` | 1 |
| `api-ms-win-core-com-l1-1-0.dll` | 7 |
| `MFPlat.DLL` | 6 |
| `MFReadWrite.dll` | 1 |
| `WINHTTP.dll` | 15 |
| `api-ms-win-core-rtlsupport-l1-1-0.dll` | 3 |
| `api-ms-win-core-synch-l1-2-1.dll` | 2 |
| `api-ms-win-core-libraryloader-l1-2-1.dll` | 1 |
| `api-ms-win-core-string-obsolete-l1-1-0.dll` | 1 |
| `api-ms-win-core-namedpipe-l1-1-0.dll` | 2 |
| `api-ms-win-core-datetime-l1-1-1.dll` | 2 |
| `bcrypt.dll` | 3 |
| `api-ms-win-core-heap-l2-1-0.dll` | 1 |
| `api-ms-win-core-interlocked-l1-1-0.dll` | 1 |
| `VCRUNTIME140.dll` | 23 |
| `VCRUNTIME140_1.dll` | 1 |
| `api-ms-win-crt-stdio-l1-1-0.dll` | 29 |
| `api-ms-win-crt-runtime-l1-1-0.dll` | 25 |
| `api-ms-win-crt-locale-l1-1-0.dll` | 2 |
| `api-ms-win-crt-time-l1-1-0.dll` | 9 |
| `api-ms-win-crt-math-l1-1-0.dll` | 41 |
| `api-ms-win-crt-convert-l1-1-0.dll` | 12 |
| `api-ms-win-crt-filesystem-l1-1-0.dll` | 4 |
| `api-ms-win-crt-string-l1-1-0.dll` | 31 |
| `api-ms-win-crt-utility-l1-1-0.dll` | 4 |
| `api-ms-win-crt-heap-l1-1-0.dll` | 5 |
