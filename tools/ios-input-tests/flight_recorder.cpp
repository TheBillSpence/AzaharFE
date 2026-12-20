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
    static_assert(NativeBytesV5 == 384);
    static_assert(RendererBytesV6 == 608);
    static_assert(CompositeBytesV7 == 736);
    static_assert(RoutingBytesV8 == 832 && StateBytesV9 == 896 && sizeof(Record) == 1064);
    static_assert(RoutingVersion + 1 == StateVersion && StateVersion + 1 == Version);
    constexpr std::size_t sizes[] = {112, 136, 224, 320, 384, 608, 736, 832, 896, 1064};
    for (unsigned i = 0; i < 10; ++i) {
        for (unsigned j = 0; j < 10; ++j)
            assert(ValidRecord(LegacyVersion + i, sizes[j]) == (i == j));
        assert(!ValidRecord(LegacyVersion + i, sizes[i] - 1));
    }
    assert(!ValidRecord(Version + 1, sizeof(Record)));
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
    {
        Scope phase{CorePhase, 5};
        Scope run{RunStage, 3};
        Scope service{RunService, 0x32};
        Scope worker{SchedulerWorker, 8};
        Mark(RunPC, 0x12345678);
        Mark(CoreSlices, 317);
        CaptureStall(&local, 3183, 4200, 640);
        CaptureStall(&local, 3183, 21300, 615);
    }
    Mark(Clean, 1);
    CaptureStall(&local, 3600, 5100, 810);
    CaptureStall(nullptr, 3800, 99999, 0);
    assert(!Get(&local, CorePhase) && !Get(&local, RunStage));
    assert(Get(&local, StallPhase) == 5 && Get(&local, StallStage) == 3);
    assert(Get(&local, StallScheduler) == (8U << 16));
    assert(Get(&local, StallService) == 0x32 && Get(&local, StallPC) == 0x12345678);
    assert(Get(&local, StallFrame) == 3183 && Get(&local, StallSlices) == 317);
    assert(Get(&local, StallMs) == 21300 && Get(&local, StallAvailableMiB) == 615);
    Mark(PipelineStartNs, ClockNs());
    FinishWait(PipelineStartNs, PipelineLastUs, PipelineMaxUs, 4121700000ULL);
    FinishWait(PipelineStartNs, PipelineLastUs, PipelineMaxUs, 53001);
    assert(Get(&local, PipelineStartNs) == 0 && Get(&local, PipelineLastUs) == 53);
    assert(Get(&local, PipelineMaxUs) == 4121700);
    RegisterCore(nullptr);
    FinishWait(PipelineStartNs, PipelineLastUs, PipelineMaxUs, 4000);
    assert(Get(&local, PipelineLastUs) == 53);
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
        for (unsigned i = PressureTick; i < Count; ++i)
            Mark(static_cast<Slot>(i), (1ULL << 38) + i);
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
    for (unsigned i = PressureTick; i < Count; ++i)
        assert(Get(r, static_cast<Slot>(i)) == (1ULL << 38) + i);
    Put(nullptr, Clean, 1);
    assert(Get(nullptr, Clean) == 0);
    munmap(r, sizeof(Record));
    close(fd);
    unlink(path);
}
