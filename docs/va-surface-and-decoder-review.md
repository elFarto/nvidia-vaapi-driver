# VA surface and decoder review

Review of `572e45a`. This is a proposed refactor of the synchronous MPEG-2
implementation. The [hardware notes](va-api-design.md#hardware-limits)
record the constraints behind the choices below.

**Select the decoder once per context. Select the storage for each write.
Fix the presentation allocation on first successful export or import.**
A context knows the codec and engines. Only the surface knows what an
external client may still be holding.

## Implementation status

The decoder interface and [surface ownership](../src/va/video/surface.c)
are in place. Each binding now borrows its own storage layout. Direct
presentation aliases the reconstruction, and conversion paths keep two
allocations. [Presentation policy](../src/va/video/presentation.c) is a
consumer hint: placement, preferred default modifier and export flavor, not a
display capability table.
The [common planner](../src/va/video/plan.c) takes an exact imported or
published allocation, or builds candidates from the surface's client modifier
list (falling back to the hint default and linear), then asks the backend to
accept a direct destination or choose a conversion and checks the references.
Staging defers slot changes until success.
Static GPU-family surface formats and maximum surface dimensions live in the
profile paths and are exposed through `rm_profile` as hardware capabilities.
`drm/layout.c` derives tiling metadata from the modifier and computes plane
geometry from explicit alignment parameters. Storage separates layout from
placement, and the storage owns the completion fence. Modern NVDEC records
its exact device modifier and negotiates a range of GOB heights; Kepler's
private field layout is not DRM-representable and always uses a separate
presentation surface.
`surface_create` validates the surface request without computing a discarded
layout, and `surface_storage_alloc` validates the immutable layout it is about
to allocate. Standalone conversion after decode and external imports remain
proposals.

## Findings at the reviewed revision

| Code | Finding and consequence |
|---|---|
| [VA configuration](../src/va/va/config.c) and [context creation](../src/va/va/context.c) | Profile enumeration intersects hardware caps with a format database. A context can be created without a VA adapter or submit function. The original 640×368 fixture bound was removed during the refactor. Backend probes only check compatibility. |
| [VA surface creation](../src/va/va/surface.c) | Only the first modifier survives. The same file knows C1B5, private tile allocation flags, DRM page kinds and export memory selection. A list containing an unsupported first choice and a workable second one can fail. |
| Former RM surfaces | Creation computes and discards a layout. Reuse checks capacity, memory kind, modifier and some flags. Two images with those same properties can have different pitches, UV offsets or field arrangements. Both private layouts use the invalid DRM modifier. |
| [VA export](../src/va/va/export.c) | Export computes the layout again and finds the storage by region pointer. The generic fallback can export linear NV12 on same-GPU Pascal when explicitly requested, yet neither MPEG-2 submission predicate accepts that case. The fallback can allocate a destination without a producer for its pixels. |
| [MPEG-2 adapter](../src/va/va/decode/mpeg2.c) | Everything from `lock_picture` onwards is submission work. It selects engines twice, allocates before locking the picture, validates references and updates the writer. Copying this into each adapter would duplicate the surface state machine. |
| [NVDEC](../src/va/nvdec/mpeg2_nvdec.c), [Kepler](../src/va/nvdec/mpeg2_mspdec.c) and [copy](../src/va/nvdec/copy.c) | One layout argument doubles as source and destination geometry. NVDEC uses the linear destination's numbers for a tiled source on Pascal. Kepler derives its field stride from the output pitch. These work because the allocations are deliberately paired. Imported pitches would invalidate that assumption. |
| [Common submission](../src/va/video/decoder.c) | A non-null presentation pointer selects Pascal copy. This would copy an aliased image onto itself. Current teardown would also free aliased storage twice. Fix both before introducing aliasing. |

## Ownership and module boundaries

Keep the VA ID pool and pinning in `va/`. Move logical surfaces and storage
out of `rm/` into a small VA-independent `video/` directory alongside
`nvdec/`. Keep the existing format table and plane arithmetic in
`drm/layout.c`. RM supplies memory, address mappings, channels and device
capabilities through the existing ABI abstraction. It should never have to
decide what a presentation surface is.

| Owner | Data and lifetime |
|---|---|
| Display | Immutable presentation policy derived from GPU selection and DRM information. Device mappings and optional standalone conversion resources live until display teardown. |
| Surface pool | One strong reference per live ID. Removing an ID drops that reference. Pictures pin target and references until release, including error paths. |
| Logical surface | Immutable requested extent, fourcc, usage and owned copy of allowed modifiers. Under its mutex keep reconstruction and presentation references, publication state, content status, generation, presented generation, writer token, last successful coded extent and any late conversion recipe. |
| Storage | Immutable physical layout and allocation properties, owned memory reference, mappings and cached PRIME fd. Each role takes a reference even when both point at one storage. Close and unmap on final release. Imported storage must retain the backing object independently of the caller's fd. |
| Decoder context | Backend instance, channels, staging, scratch and codec auxiliary state keyed by surface identity and generation. Drop the unused surface aux region. Retire auxiliary entries on reuse or destruction without keeping dead images alive indefinitely. |
| Submission | Borrowed immutable bindings to pinned storage, coded dimensions, ordered reference slots and an explicit output operation. Valid through the final GPU wait. |

Keep the context ID as an opaque writer token within the display. The
[pool](../src/va/va/pool.c) assigns never-reused 32-bit IDs from one
driver-level counter and fails on exhaustion. Comparison with the live
decoder's token suffices for same-context references.
There is no decoder pointer to clear or dereference after context destruction.
A later writer replaces the token on successful submission. A late export
must work without a live writer.

### Layout belongs to the allocation

Keep three sizes distinct. The surface extent is what PRIME reports.
The picture supplies coded dimensions, committed to the decoder and surface
after success. Plane pitches, padded heights and byte offsets describe
storage. A 640×360 picture can use 384 allocated luma rows. Neither number
should be inferred from the other on export.

Use one immutable image description for both allocation and subsequent
validation. Start with the current single-object implementation.

```c
enum nv_image_kind {
    NV_IMAGE_LINEAR,
    NV_IMAGE_BLOCK_LINEAR,
    NV_IMAGE_VP5_FIELDS,
};

struct nv_image_spec {
    enum nv_image_kind kind;
    nv_layout layout;             /* extent, format, planes and byte sizes */
    enum rm_memory_kind memory;
    uint64_t alignment;
    uint32_t memory_flags;
    enum nv_export_method method; /* none, NVKMS or userspace GEM */
    union {
        struct nv_block_layout block; /* block height, sector and page kind */
        struct nv_vp5_layout fields;  /* tile stride, Y/UV field byte offsets */
    };
};
```

A private tiled image still needs a positive description of its tiling.
Derive a DRM modifier only for a representable layout. Zero means linear.
Convert byte offsets into engine units at packet emission after validation.
Keep VP5 field offsets separate from the linear output plane table. If field
placement changes with coded height, construct a new compatible view or
replace the private image. Never mutate published geometry. Extend the
object table with per-object modifiers when implementing multi-object import.

## Choosing a route

`nv_surface_plan_decode` and `nv_surface_plan_export` share the presentation
selection in `video/plan.c`. They return allocation specs and a keep, allocate
or share decision per role. Decode also selects the output operation.
Planning performs no allocation or GPU work. `nv_surface_stage_locked`
acquires the planned storage and `nv_surface_finish_locked` commits or
discards it.
The DRM fd indicates the intended consumer. An unknown eventual importer
cannot be deduced from the export flags.

| Producer and consumer | Reconstruction in VRAM | Presentation | Operation |
|---|---|---|---|
| Modern NVDEC, same NVIDIA GPU with matching DRM metadata | Two-GOB block-linear NV12 | Same allocation, NVIDIA modifier, NVKMS | Direct |
| Kepler, same GPU | VP5 split fields | 64×16 block-linear NV12, NVKMS | MSPPP |
| Kepler or supported Pascal, other NVIDIA GPU | VP5 fields or two-GOB NV12 | Linear RM system memory, NVKMS | MSPPP or C1B5 |
| Kepler or supported Pascal, tested Intel consumer | As above | Linear shared pages, userspace GEM | MSPPP or C1B5 |

Keep same-GPU Pascal linear output as a **candidate for testing**. Require
a verified destination and copy path before enabling it. Do not generalise
the Intel result to every foreign DRM driver. Keep separate-layer RG88
versus GR88 selection in one consumer-aware descriptor helper. Composed and
separate exports are views of the same bytes.

1. Filter by format, allowed modifiers, consumer, available engines and
   export mechanism. Treat an absent modifier list as unconstrained. Reject
   an empty intersection. A usage hint can inform preference but cannot
   prove compatibility.
2. If presentation is published or imported, it is the only destination.
   Try it as reconstruction first. Otherwise prefer direct export of an
   existing compatible reconstruction, then a new direct allocation, then
   a verified conversion with reuse of private storage where possible.
   On first export of a completed image the source is fixed too. Allocating
   a new empty reconstruction is only legal for a fresh write.
3. Validate decode writes **and** prediction reads. Check device mapping,
   memory domain and flags, alignment, address range, format, tiling,
   field offsets, pitch, padding and plane bounds. MPEG-2 programs one
   pitch and offset set for all references. Check each against that set,
   alongside writer, content and coded size. References never use a copy.
4. Validate the source/destination pair separately. C1B5's single transfer
   needs equal pitches and UV placement, a two-GOB source, a linear
   destination and enough bytes in both. MSPPP needs its representable
   stride, field geometry and either a linear or native block-linear
   destination. Reject unsupported pairs before GPU work.
   Film grain synthesis forces distinct images even with equal layouts.
5. Allocate provisional storage and validate the actual mapped addresses.
   Commit only after success. On a pre-submit failure retain the previous
   image. If a queued write may have damaged it, stop the queued channels
   with `NVA06F_CTRL_CMD_STOP_CHANNEL` before releasing pins and mark
   affected content failed. If RM cannot confirm the stop, quarantine the
   channels, workspace and affected surface storages until device teardown.
   Channel allocation must enable the PBDMA host-acquire timeout and host
   acquires must enable switch-on-failure, so stopped queues cannot remain
   blocked forever.

### Export timing

* **Export first** chooses a default from verified presentation options
  without requiring a decoder. Check that at least one implemented producer
  can fill it. Publish only after descriptor construction succeeds. Subsequent
  writes either alias that storage or update it in the same submission.
* **Decode first** initially preserve the current eager conversion on Kepler
  and cross-GPU Pascal. Direct NVDEC needs only one allocation. Once standalone
  conversion works, defer detached output until first export to save memory
  and work on reference-only pictures.
* **Late conversion** uses a saved, self-contained recipe and device-owned
  resources. No borrowed picture, decoder or auxiliary pointers. Retry a
  failed standalone conversion from valid reconstruction. Advance the
  presented generation only on success.
* **Repeated export** duplicates the cached fd. Check content validity before
  comparing generations. A published detached destination must be refreshed
  on every subsequent decode even if no new export call arrives. Reject
  writable detached exports until there is a coherent write-back design.

## Backend dispatch

Keep `nv_va_codec_ops` for incremental VA parsing. Move the shared
`nv_picture` and codec picture headers to `video/`. Keep the embedded
`nvdec_mpeg2_pic_s` so the adapter can fill syntax once. The backend fills
hardware-dependent fields in its staging copy. Put references in an ordered
array in the common picture, with named MPEG-2 forward/backward indices.
Preserve absent slots and duplicates. Deduplicate only for locking.

The [backend interface](../src/va/video/decoder.h) supplies two pure
callbacks for planning.

```c
int (*plan)(const nv_decoder *dec, const nv_picture *pic,
            const nv_surface_alloc *presentation, nv_decode_plan *out);
bool (*reference_compatible)(const nv_surface_alloc *target, const nv_surface_alloc *ref);
```

The returned plan selects the reconstruction allocation and output operation.
The backend reads addresses solely from bindings. Each view carries a borrowed
layout, mapped address and accessible length. Both MPEG-2 backends require
matching reference geometry because their packets program a single set of
pitches and field offsets. A future backend can supply its own comparison.

For deferred output, store a static converter callback and its parameters
in the recipe. This specialises the original design's `present` callback
by conversion engine, allowing several codecs to share it. Invoke it only
for first export after decode.

### Selection and execution

1. In `video/decoder.c` register `nv_mpeg2_mspdec_ops` and
   `nv_mpeg2_nvdec_ops`. Probe known protocol families using the selected
   RM profile and codec caps. Require MSVLD and MSPDEC for VP5, plus MSPPP
   for the current presentation routes. RM discovery records PPP engine
   and class availability. Modern MPEG-2 uses
   the supported NVDEC classes and profile parameters. C1B5 is an optional
   output capability, independent of codec selection.
2. Resolve the VA adapter and backend together for each profile, entrypoint
   and RT format. Intersect hardware capabilities, implemented picture features
   and available output routes. Cache the result on the display.
   Use it for enumeration, config creation, surface attributes and context
   creation. Distinguish coded limits from padded surface sizes. Until
   backend surface limits are known separately, use the maximum picture
   sizes as the maximum surface sizes; `VAConfigAttribMaxPictureWidth` and
   `VAConfigAttribMaxPictureHeight` still report the picture limits. Pick the
   first compatible implementation in a documented preference order and
   log it. Avoid reselecting after an execution error.
3. Store the chosen ops and config on the decoder. Open channels lazily,
   clean up partial opens and allow close on unopened instances. Context
   code calls only `nv_decoder_submit_picture(dec, pic)` after adapter
   `finish`. Remove `ctx->submit`, the adapter's hardware includes and the
   temporary overwrite of `decoder.coded`. Use picture dimensions during
   execution and commit them on success.
4. Common submission locks the unique pinned surfaces in address order,
   validates references, plans, stages storage and binds images.
   Export shares the same surface lock from selection through publication.
   Never hold a VA pool lock across submission or waits.
5. Backend `decode` owns engine ordering. Keep MSVLD → MSPDEC → MSPPP
   and NVDEC → C1B5 GPU dependencies with a single final CPU wait.
   Direct output waits for decode alone. Distinguish rejection before
   submission from possible partial execution via the decoder failure state;
   completed pictures with firmware status errors return the error without
   closing the channel. Common submission commits the result, quarantines
   unstopped channels when needed and unlocks. The adapter's existing
   `release` callback commits matrices only on success and drops picture pins.

## Migration and checks

1. Add registry selection and move submission out of the adapter with
   existing eager allocations unchanged. Replace the test-only submit hook
   in [va_mpeg2.c](../tests/va_mpeg2.c) with a fake backend. Test missing
   adapters, missing PPP, missing copy engine, unsupported profiles and
   VP5 hardware dimensions in [va_profiles.c](../tests/va_profiles.c).
2. Store exact layouts, switch packets to explicit bindings and make
   storage reference counted before enabling aliasing. Test final release
   once, duplicate reference slots, reused targets, failed submissions
   and context destruction before export.
3. Replace both VA allocation paths with the same planner. Table-test every
   route above, explicit linear, unsupported first modifier, UV offset or
   pitch mismatch at equal size, and export before and after decode.
   Check stable DMA-BUF identity, fresh fds, both layer views and pixels
   after a second write through the original fd.
4. Add standalone converters separately. Enable deferred output only after
   testing first export after context destruction, conversion retry and
   no additional copies on repeated exports. Keep imports disabled until
   their exact layouts, object lifetimes and synchronisation are validated.

At each step rerun [both MPEG-2 fixtures](../tests/hardware.py)
and the [EGL comparison](../tests/va_mpeg2_egl.c) on the available direct,
MSPPP and copy paths. Include 284×160 and padded 640×360 cases to catch
accidental coupling of coded dimensions, pitch and exposed extent.
