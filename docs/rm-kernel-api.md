# NVIDIA RM kernel API on Linux

This is the userspace ABI used by the [GPU initialization](gpu-initialization.md) and [MPEG-2 decoder](mpeg2-nvdec.md). The request numbers below are Linux ioctl **operation numbers**. SDK function identifiers such as `NV04_MAP_MEMORY_DMA`, object classes and RM control IDs have their own namespaces.

## Calling convention and return values

Open the NVIDIA character devices with `O_RDWR | O_CLOEXEC`. Build a request with `_IOC(_IOC_READ | _IOC_WRITE, 'F', nr, size)`, where `size` is the byte size of the outer payload. For example, the 48-byte `NVOS64_PARAMETERS` gives `0xc030462b` for allocation on x86-64. Zero-initialize payloads and use the SDK types and alignment annotations, including `NvP64` for userspace pointers. Keep pointed-to blocks valid for the duration of the ioctl. For a payload too large for the direct form, use `NV_ESC_IOCTL_XFER_CMD` with `nv_ioctl_xfer_t` (`cmd` is the operation number, `size` the real byte size, `ptr` the userspace address). The traced userspace uses this form above 4 KiB. [Linux ioctl numbers](../open-gpu-kernel-modules/kernel-open/common/inc/nv-ioctl-numbers.h) · [Linux ioctl payloads](../open-gpu-kernel-modules/kernel-open/common/inc/nv-ioctl.h) · [RM escape numbers](../open-gpu-kernel-modules/src/nvidia/arch/nvalloc/unix/include/nv_escape.h)

Check two results. Linux `ioctl()` returns zero on successful transport or `-1` with `errno` on a syscall failure. For operations with a payload `status`, the RM operation succeeds when that field is `NV_OK` (zero). Version negotiation uses its `reply` field. Outputs such as addresses, handles and fds come back in the payload. Treat `NV_ERR_INVALID_CLIENT` as an RM result and check the root handle and fd association as well as the allocation payloads of preceding calls. [RM status definitions](../open-gpu-kernel-modules/src/common/sdk/nvidia/inc/nvstatuscodes.h) · [Kernel ioctl dispatcher](../open-gpu-kernel-modules/kernel-open/nvidia/nv.c) · [RM escape dispatcher](../open-gpu-kernel-modules/src/nvidia/arch/nvalloc/unix/src/escape.c)

## Linux device operations

| Operation | Where and input | Output on success |
| --- | --- | --- |
| `CHECK_VERSION_STR` (`0xd2`) | Control fd, `nv_ioctl_rm_api_version_t`. Set `cmd=NV_RM_API_VERSION_CMD_STRICT` and supply the loaded driver's version in the 64-byte string. The header also defines relaxed and query modes. | `reply=NV_RM_API_VERSION_REPLY_RECOGNIZED` for the successful strict handshake. |
| `CARD_INFO` (`0xc8`) | Control fd, zeroed array of `nv_ioctl_card_info_t`. The request size is the array size in bytes. The prototype provides 32 entries. | Valid entries contain the GPU ID, Linux minor and PCI address, among other fields. |
| `REGISTER_FD` (`0xc9`) | In this sequence, the per-GPU fd. Supply `nv_ioctl_register_fd_t.ctl_fd` with the main control fd. | Associates the file with that control file until close. No output fields. |
| `ATTACH_GPUS_TO_FD` (`0xd4`) | Control fd, array of `NvU32` GPU IDs from card info. The payload size gives the count. Use a fresh fd and one ID for a single-GPU export. | The file holds references to the listed GPUs. No output fields. |
| `SYS_PARAMS` (`0xd6`) | Control fd, `nv_ioctl_sys_params_t.memblock_size`. Optional system configuration seen in library traces. | No output fields. The standalone decoder does not issue it. |
| `EXPORT_TO_DMABUF_FD` (`0xd9`) | Per-GPU fd, `nv_ioctl_export_to_dma_buf_fd_t`. For a new single-object export set `fd=-1`, `hClient`, `totalObjects=numObjects=1`, `index=0`, `totalSize`, `handles[0]`, `offsets[0]`, `sizes[0]`, default mapping type and desired `bAllowMmap`. | `status` and an owned DMA-BUF `fd`. This path works for the prototype's linear system-memory reference image. The verified VRAM path uses the DRM import route below. |

[Linux ioctl payload definitions](../open-gpu-kernel-modules/kernel-open/common/inc/nv-ioctl.h) · [Linux device dispatch](../open-gpu-kernel-modules/kernel-open/nvidia/nv.c)

## Resource operations

Unless indicated otherwise, issue these calls on the main control fd. Use handles from the same RM client for the ordinary allocation, mapping and control path.

| Operation | Payload and parameters | Output on success |
| --- | --- | --- |
| `RM_ALLOC` (`0x2b`) | `NVOS64_PARAMETERS` (the dispatcher also accepts `NVOS21_PARAMETERS`). `hRoot` is the client, `hObjectParent` the owning object, `hObjectNew` the requested handle, and `hClass` the class ID. `pAllocParms` points to the class-specific struct. `paramsSize` is its size, or zero where RM infers the size for the class. Leave `pRightsRequested` and `flags` zero for ordinary allocations. | `status`, `hObjectNew`, and any class-specific outputs written through `pAllocParms`. For the root request use class `NV01_ROOT` and zero the remaining inputs. Linux maps that request to `NV01_ROOT_CLIENT` and returns the client handle in `hObjectNew`. |
| `RM_CONTROL` (`0x2a`) | `NVOS54_PARAMETERS`. Supply `hClient`, target `hObject`, class-specific `cmd`, `params` pointer and `paramsSize`. Leave outer `flags` zero unless the interface specifies otherwise. | `status` and any outputs in the control-specific struct. The target class, command ID and parameter type come from the SDK control headers. |
| `RM_FREE` (`0x29`) | `NVOS00_PARAMETERS`. Supply `hRoot`, `hObjectParent`, `hObjectOld`. To destroy the client tree, pass the client handle in all three. | `status`. The handle is released, subject to resource lifetimes and outstanding references. |
| `RM_DUP_OBJECT` (`0x34`) | `NVOS55_PARAMETERS`. Supply destination `hClient`, `hParent`, requested `hObject`, source `hClientSrc` and `hObjectSrc`. Ordinary flags are `NV04_DUP_HANDLE_FLAGS_NONE`. | `status` and destination `hObject`. Duplication creates a reference to the existing resource. |
| `RM_ALLOC_MEMORY` (`0x27`) | **Per-GPU fd**. Use Linux's `nv_ioctl_nvos02_parameters_with_fd`. For the decoder's system memory set inner `hRoot`, `hObjectParent` (device), `hObjectNew`, class `NV01_MEMORY_SYSTEM`, `limit=bytes-1`, and `NVOS02_FLAGS` physicality/coherency. Leave `pMemory` zero for this allocation and supply a fresh control fd in the outer `fd`. | Inner `status` and allocation results. Map the supplied auxiliary fd with `mmap(..., MAP_SHARED, fd, 0)` for CPU access, then close it. Retain the mapping and RM handle. On zero-FB GPUs, local block-linear images also use class `NV01_MEMORY_SYSTEM`; see [unified memory notes](rm-portability.md#unified-memory-zero-fb). |
| `RM_MAP_MEMORY` (`0x4e`) | `nv_ioctl_nvos33_parameters_with_fd`. Inner `NVOS33_PARAMETERS` takes `hClient`, `hDevice` (subdevice for this decoder's CPU maps), `hMemory`, byte `offset`, byte `length` and map `flags`. Use read/write access (zero) and a fresh matching GPU fd in the outer `fd` for USERD, USERMODE and local-user memory. | Inner `status` and `pLinearAddress` cookie. Map the auxiliary fd at file offset zero for the page-rounded length including the cookie's page offset. Add that page offset to the returned CPU mapping base. Save the full cookie for unmapping. |
| `RM_UNMAP_MEMORY` (`0x4f`) | `NVOS34_PARAMETERS`. Release the CPU mapping with `munmap` using the original base and page-rounded length. Then supply matching client, device, memory, flags and original `pLinearAddress`. | `status`. |
| `RM_MAP_MEMORY_DMA` (`0x57`) | `NVOS46_PARAMETERS` (64 bytes). `hClient` owns the handles, `hDevice` selects the device or subdevice, `hDma` selects the virtual memory object, and `hMemory` selects backing storage. Supply byte `offset` and `length` and the `NVOS46_FLAGS` for page size, cache snoop and deferred TLB invalidation as needed. `flags2` and `kindOverride` are zero in this path. Start with `dmaOffset=0` for the tested allocations. Fixed-offset mappings have additional rules in the header. | `status` and GPU byte address in `dmaOffset` at offset `0x30`. |
| `RM_UNMAP_MEMORY_DMA` (`0x58`) | `NVOS47_PARAMETERS`. Supply client, device, DMA and memory handles, the returned `dmaOffset`, `flags` and byte `size` (zero for the full mapping). | `status`. Deferred invalidation requires a subsequent device TLB invalidation. |

[SDK RM payloads and flags](../open-gpu-kernel-modules/src/common/sdk/nvidia/inc/nvos.h) · [Linux fd wrappers](../open-gpu-kernel-modules/src/nvidia/arch/nvalloc/unix/include/nv-unix-nvos-params-wrappers.h) · [Object and control dispatch](../open-gpu-kernel-modules/src/nvidia/arch/nvalloc/unix/src/escape.c)

## Optional diagnostics and event operations

The semaphore-based decoder does not require a kernel event queue. These operations are useful when reading library traces or diagnosing device setup.

| Operation | Where and input | Output on success |
| --- | --- | --- |
| `WAIT_OPEN_COMPLETE` (`0xda`) | Per-GPU fd, zeroed `nv_ioctl_wait_open_complete_t`. | `rc` and `adapterStatus` from device-open processing. |
| `STATUS_CODE` (`0xd1`) | Control fd, `nv_ioctl_status_code_t` with PCI domain, bus and slot. | `status` is the queried adapter status. |
| `QUERY_DEVICE_INTR` (`0xd5`) | Per-GPU fd, zeroed `nv_ioctl_query_device_intr_t`. | `intrStatus` is the interrupt register value and `status=NV_OK`. |
| `ALLOC_OS_EVENT` / `FREE_OS_EVENT` (`0xce` / `0xcf`) | Use `nv_ioctl_alloc_os_event_t` or `nv_ioctl_free_os_event_t` with `hClient` and the event `fd`. The Linux handlers use the ioctl file context, client and event fd. The shared payload includes `hDevice`. | `Status`. Creates or removes the OS event association. |
| `RM_GET_EVENT_DATA` (`0x52`) | Event queue fd, `NVOS41_PARAMETERS.pEvent` pointing to writable `NvUnixEvent` storage. | `status`, `MoreEvents` and event data including object handle and notification index. |
| `RM_UPDATE_DEVICE_MAPPING_INFO` (`0x5e`) | Control fd, `NVOS56_PARAMETERS` with client, device, memory and old/new CPU addresses. | `status`. Updates RM's mapping bookkeeping when the CPU mapping changes address. |

For mapping diagnostics, the root control `NV0000_CTRL_CMD_CLIENT_GET_ADDR_SPACE_TYPE` (`0xd01`) takes the memory object's `hObject` and intended `mapFlags`. It returns `addrSpaceType`, with named results for system, video and register memory among others. [Client address-space query](../open-gpu-kernel-modules/src/common/sdk/nvidia/inc/ctrl/ctrl0000/ctrl0000client.h) · [Linux event handlers](../open-gpu-kernel-modules/src/nvidia/arch/nvalloc/unix/src/osapi.c)

## Sharing a VRAM object with DRM

On the source client root, send `NV0000_CTRL_CMD_OS_UNIX_EXPORT_OBJECT_TO_FD` via `RM_CONTROL` with `NV0000_CTRL_OS_UNIX_EXPORT_OBJECT_TO_FD_PARAMS`. The destination is a fresh control fd attached to the same GPU. Set `object.type=NV0000_CTRL_OS_UNIX_EXPORT_OBJECT_TYPE_RM` and supply the memory object's device, parent and handle as `object.data.rmObject`. Success installs the exported reference on the supplied fd. The DRM driver can then import that reference as an NvKms memory object and export a GEM PRIME fd. The [MPEG-2 export sequence](mpeg2-nvdec.md#directly-share-the-mpeg-2-decode-and-reference-surface) gives the layout parameters. [Unix object control](../open-gpu-kernel-modules/src/common/sdk/nvidia/inc/ctrl/ctrl0000/ctrl0000unix.h) · [NvKms memory import parameters](../open-gpu-kernel-modules/src/nvidia-modeset/kapi/interface/nvkms-kapi-private.h)
