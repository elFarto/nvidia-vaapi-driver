# Driver development

Start with [migration from master](migration.md), the [test matrix](testing-infrastructure.md)
and [application playback](va-playback.md). The [codec inventory](nvdec-codec-coverage.md)
links hardware results to codec-specific notes. Check the GPU, driver version and
client used for each result.

## Implementation

- [VA entry points](../src/va/va/vtable.c) dispatch to the driver pools and
  [codec frontends](../src/va/va/decode). [Decoder selection](../src/va/video/decoder.c)
  connects them to the [hardware backends](../src/va/nvdec).
- [Picture submission](../src/va/va/submit.c) queues work and retires jobs.
  See [surface storage](nvdec-surfaces.md), [DMA-BUF import](nvdec-client-import.md)
  and [Vulkan presentation](va-vulkan-import.md) for layout constraints.
- [GPU initialisation](gpu-initialization.md), [RM kernel API](rm-kernel-api.md),
  [portability](rm-portability.md) and [capabilities](nvdec-capabilities.md)
  describe hardware discovery and submission. Use the [RM tracer](rm-tracer.md)
  to investigate new hardware.

## Design history

The [VA design](va-api-design.md) and [surface review](va-surface-and-decoder-review.md)
include earlier synchronous designs and proposed interfaces. Consult the current
headers and tests for implemented behaviour. Historical issue links point to
the project that collected the original traces.
