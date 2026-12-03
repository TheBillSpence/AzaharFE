#include "citra_libretro/ios_flight_recorder.h"
#include <cassert>
#include <cstdlib>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

int main() {
    using namespace AZFlight;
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
        _exit(0);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    auto* r = static_cast<Record*>(mmap(nullptr, sizeof(Record), PROT_READ, MAP_SHARED, fd, 0));
    assert(r != MAP_FAILED);
    assert(Get(r, Magic) == Version && Get(r, Session) == 3 && Get(r, Clean) == 0);
    assert(Get(r, FramePhase) == Frame(1234, 2) && Get(r, MetalWorker) == 8);
    assert(Get(r, JitCore0) == Jit(0x3019e0, true));
    Put(nullptr, Clean, 1);
    assert(Get(nullptr, Clean) == 0);
    munmap(r, sizeof(Record));
    close(fd);
    unlink(path);
}
