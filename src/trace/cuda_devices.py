"""List visible CUDA ordinals and PCI bus IDs in the trace client's environment."""
import ctypes as ct
import sys


def check(status):
    if status:
        raise RuntimeError(f"CUDA driver error {status}")


def main():
    cuda = ct.CDLL("libcuda.so.1")
    check(cuda.cuInit(0))
    count = ct.c_int()
    check(cuda.cuDeviceGetCount(ct.byref(count)))
    for ordinal in range(count.value):
        device = ct.c_int()
        bus = ct.create_string_buffer(32)
        check(cuda.cuDeviceGet(ct.byref(device), ordinal))
        check(cuda.cuDeviceGetPCIBusId(bus, len(bus), device))
        print(ordinal, bus.value.decode("ascii").lower())


if __name__ == "__main__":
    try:
        main()
    except (OSError, AttributeError, RuntimeError) as error:
        sys.exit(str(error))
