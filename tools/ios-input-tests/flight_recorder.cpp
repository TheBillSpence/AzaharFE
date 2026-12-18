#include "citra_libretro/ios_flight_recorder.h"
#include <cassert>
#include <cstdlib>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

int main() {
    using namespace AZFlight;
    static_assert(LegacyBytes == 112);
    static_assert(AllocationBytesV2 == 136);
    static_assert(CoreBytesV3 == 224);
    static_assert(GpuBytesV4 == 320);
    static_assert(sizeof(Record) == 384);
    static_assert(GpuVersion + 1 == Version);
    Record local{};
    RegisterCore(&local);
    {
        Scope outer{CorePhase, 5};
        assert(Get(&local, CorePhase) == 5);
        {
            Scope inner{CorePhase, 6};
            assert(Get(&local, CorePhase) == 6);
        }
        assert(Get(&local, CorePhase) == 5);
        {
            RoleScope role{Role::Worker};
            Scope driver{DriverSlot(), 2};
            assert(Get(&local, DriverWorker) == 2);
            assert(Get(&local, DriverProducer) == 0);
        }
        assert(DriverSlot() == Count && Get(&local, DriverWorker) == 0);
    }
    assert(Get(&local, CorePhase) == 0);
    RegisterCore(nullptr);
    {
        Scope disabled{CorePhase, 5};
        Scope unknown{DriverSlot(), 2};
    }
    char path[] = "/tmp/azflight-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    assert(ftruncate(fd, sizeof(Record)) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        auto* r = static_cast<Record*>(mmap(nullptr, sizeof(Record), PROT_READ | PROT_WRITE,
                                            MAP_SHARED, fd, 0));
        if (r == MAP_FAILED) _exit(1);
        Put(r, Magic, Version);
        Put(r, Session, 3);
        Put(r, FramePhase, Frame(1234, 2));
        Put(r, MetalWorker, 8);
        Put(r, JitCore0, Jit(0x3019e0, true));
        RegisterCore(r);
        Scope core{CorePhase, 5};
        Scope present{PresentPhase, 5};
        Scope scheduler{SchedulerProducer, 8};
        Mark(VideoReturned, 1235);
        Mark(CpuStart, BundleRunning);
        Mark(PermissionWaitMs, 75);
        Mark(AotTicks, 1ULL << 36);
        Mark(AotFallbackTicks, 67);
        Mark(FailureWait, 2);
        Publish(r, FailureContextReady, 5);
        _exit(0);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    auto* r = static_cast<Record*>(mmap(nullptr, sizeof(Record), PROT_READ, MAP_SHARED, fd, 0));
    assert(r != MAP_FAILED);
    assert(Get(r, Magic) == Version && Get(r, Session) == 3 && Get(r, Clean) == 0);
    assert(Get(r, FramePhase) == Frame(1234, 2) && Get(r, MetalWorker) == 8);
    assert(Get(r, JitCore0) == Jit(0x3019e0, true));
    assert(Get(r, CorePhase) == 5 && Get(r, PresentPhase) == 5);
    assert(Get(r, SchedulerProducer) == 8 && Get(r, VideoReturned) == 1235);
    assert(ReadPublished(r, FailureContextReady) == 5 && Get(r, FailureWait) == 2);
    assert(Get(r, CpuStart) == BundleRunning && Get(r, PermissionWaitMs) == 75);
    assert(Get(r, AotTicks) == (1ULL << 36) && Get(r, AotFallbackTicks) == 67);
    assert(CpuName(Get(r, CpuStart))[0] == 'n' && CpuName(999)[0] == 'u');
    Put(nullptr, Clean, 1);
    assert(Get(nullptr, Clean) == 0);
    munmap(r, sizeof(Record));
    close(fd);
    unlink(path);
}
