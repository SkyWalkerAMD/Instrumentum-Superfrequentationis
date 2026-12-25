// SPDX-License-Identifier: GPL-2.0-only
// No Qt, OS adapter, device access or privileged instructions.
#ifdef NDEBUG
#error "Core regression assertions must stay enabled"
#endif
#include "../core/hardware.h"
#include "../core/r8_hw_transport.h"
#include "../core/board_panel_registry.h"
#include <cassert>
#include <cerrno>
#include <atomic>
#include <iostream>
#include <thread>
#include <utility>
#include <vector>

using namespace octool::core;

struct Reference : HardwareBackend {
    int calls = 0, cpuCalls = 0, error = 0;
    mutable int backendCalls = 0;
    Request last;
    unsigned lastCpu = 0;
    std::uint32_t lastLeaf = 0, lastSubleaf = 0;
    Reply execute(const Request &request) override {
        ++calls; last = request;
        Reply reply; reply.error = error; reply.value = 0xfedcba9876543210ULL;
        return reply;
    }
    CpuIdReply cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf) override {
        ++cpuCalls; lastCpu = cpu; lastLeaf = leaf; lastSubleaf = subleaf;
        CpuIdReply reply; reply.error = error;
        // Poison on error too: the service must suppress every output word.
        for (auto &word : reply.words) word = UINT32_MAX;
        return reply;
    }
    Backend backend(Space) const override {
        ++backendCalls;
        return Backend::Module;
    }
};

static void invalidRequestsDoNotReachBackend()
{
    std::unique_ptr<Reference> owner(new Reference);
    auto &reference = *owner;
    HardwareService service(std::move(owner));
    auto reject = [&](const Request &r, ValidationError expected) {
        assert(validateRequest(r) == expected);
        const auto result = service.execute(r);
        assert(result.error == -EINVAL && result.value == 0);
        assert(reference.calls == 0);
    };
    Request r;
    r.space = static_cast<Space>(99); reject(r, ValidationError::InvalidSpace);
    assert(service.backend(r.space) == Backend::Unavailable && reference.backendCalls == 0);
    for (auto space : {Space::Msr, Space::Memory, Space::Pci, Space::Io, Space::Ec}) {
        for (int width : {-1, 0, 3, 9}) {
            r = Request{}; r.space = space; r.width = width;
            reject(r, ValidationError::InvalidWidth);
        }
    }
    r = Request{}; r.address = 0x100000000ULL; reject(r, ValidationError::InvalidMsr);
    r.address = 0; r.width = 4; reject(r, ValidationError::InvalidMsr);
    for (unsigned field = 0; field < 6; ++field) {
        r = Request{}; r.space = Space::Pci; r.width = 4;
        if (field == 0) r.bus = 256;
        if (field == 1) r.device = 32;
        if (field == 2) r.function = 8;
        if (field == 3) r.address = 256;
        if (field == 4) r.address = 254;
        if (field == 5) r.width = 8;
        reject(r, ValidationError::InvalidPci);
    }
    r = Request{}; r.space = Space::Io; r.width = 8; r.address = 0x62; reject(r, ValidationError::InvalidIo);
    r = Request{}; r.space = Space::Io; r.width = 1; r.address = 0x10000; reject(r, ValidationError::InvalidIo);
    r = Request{}; r.space = Space::Io; r.width = 2; r.address = 0xffff; reject(r, ValidationError::InvalidIo);
    r = Request{}; r.space = Space::Io; r.width = 4; r.address = 0xfffd; reject(r, ValidationError::InvalidIo);
    r = Request{}; r.space = Space::Io; r.width = 1; r.write = true; r.address = 0x66; r.value = 0x100;
    reject(r, ValidationError::ValueOverflow);
    r = Request{}; r.space = Space::Ec; r.width = 2; r.address = 0x00; reject(r, ValidationError::InvalidEc);
    r = Request{}; r.space = Space::Ec; r.width = 1; r.address = 0x100; reject(r, ValidationError::InvalidEc);
    r = Request{}; r.space = Space::Ec; r.width = 1; r.write = true; r.address = 0x20; r.value = 0x100;
    reject(r, ValidationError::ValueOverflow);
    r = Request{}; r.space = Space::Pci; r.width = 4; r.address = 2;
    reject(r, ValidationError::UnalignedAddress);
    r = Request{}; r.space = Space::Memory; r.address = UINT64_MAX;
    reject(r, ValidationError::UnalignedAddress);
    for (int width : {1, 2, 4}) {
        r = Request{}; r.space = Space::Memory; r.width = width; r.write = true;
        r.value = std::uint64_t(1) << (width * 8);
        reject(r, ValidationError::ValueOverflow);
    }
}

static void validRequestsRetainAllFields()
{
    std::unique_ptr<Reference> owner(new Reference);
    auto &reference = *owner;
    HardwareService service(std::move(owner));
    assert(reference.calls == 0 && reference.cpuCalls == 0 && reference.backendCalls == 0);
    Request r; r.address = UINT32_MAX; r.cpu = 513;
    assert(service.execute(r).value == 0xfedcba9876543210ULL);
    assert(reference.last.cpu == 513 && reference.last.address == UINT32_MAX && !reference.last.write);
    for (int width : {1, 2, 4, 8}) {
        r = Request{}; r.space = Space::Memory; r.width = width;
        r.address = UINT64_MAX - std::uint64_t(width - 1);
        assert(service.execute(r).error == 0);
        assert(reference.last.address == r.address && reference.last.width == width);
        r.write = true; r.value = width == 8 ? UINT64_MAX : (std::uint64_t(1) << (8 * width)) - 1;
        assert(service.execute(r).value == r.value);
        assert(reference.last.write && reference.last.value == r.value);
    }
    for (int width : {1, 2, 4}) {
        r = Request{}; r.space = Space::Pci; r.width = width;
        r.bus = 255; r.device = 31; r.function = 7; r.address = unsigned(256 - width);
        assert(service.execute(r).error == 0);
        assert(reference.last.bus == 255 && reference.last.device == 31 && reference.last.function == 7);
        assert(reference.last.address == r.address && reference.last.width == width);
    }
    for (int width : {1, 2, 4}) {
        r = Request{}; r.space = Space::Io; r.width = width;
        r.address = static_cast<std::uint64_t>(0x10000 - width);
        assert(service.execute(r).error == 0);
        assert(reference.last.space == Space::Io && reference.last.address == r.address && reference.last.width == width);
        r.write = true; r.value = width == 4 ? UINT32_MAX : (std::uint64_t(1) << (8 * width)) - 1;
        assert(service.execute(r).value == r.value);
    }
    // Unaligned x86 I/O ports (e.g. 0x61 word) remain valid.
    r = Request{}; r.space = Space::Io; r.width = 2; r.address = 0x61;
    assert(service.execute(r).error == 0 && reference.last.address == 0x61);
    r = Request{}; r.space = Space::Ec; r.width = 1; r.address = 0xff;
    assert(service.execute(r).error == 0 && reference.last.space == Space::Ec && reference.last.address == 0xff);
    r.write = true; r.value = 0xab;
    assert(service.execute(r).value == 0xab && reference.last.write && reference.last.value == 0xab);
    const auto id = service.cpuid(513, 0x8000001e, 7);
    assert(id.error == 0 && id.words[3] == UINT32_MAX);
    assert(reference.lastCpu == 513 && reference.lastLeaf == 0x8000001e && reference.lastSubleaf == 7);
    for (auto space : {Space::Msr, Space::Memory, Space::Pci, Space::Io, Space::Ec})
        assert(service.backend(space) == Backend::Module);
    // Exercise R8SessionBus, r8MmioRead/Write, R8EcArbitrationGuard, R8VrmController, and PanelActionTable.
    struct VirtualClock final : R8Clock {
        std::uint64_t t = 0;
        std::uint64_t nowUs() const override { return t; }
        int delayUs(std::uint32_t us) override { t += us; return 0; }
    } vclock;
    assert(service.transaction([&](HardwareSession &session) {
        R8SessionBus bus(session, vclock);
        std::uint32_t ioOut = 0;
        assert(bus.ioRead(0x62, 1, ioOut) == 0 && ioOut == 0x76543210u);
        assert(bus.ioWrite(0x66, 1, 0x80u) == 0);
        std::uint8_t ecOut = 0;
        assert(bus.ecRead(0x20, ecOut) == 0 && ecOut == 0x10u);
        assert(bus.ecWrite(0x20, 0x5au) == 0);
        std::uint64_t mmioOut = 0;
        assert(r8MmioRead(bus, 0x2000029b000ULL, 0x10, 4, mmioOut) == 0);
        assert(reference.last.address == 0x2000029b010ULL);
        assert(r8MmioWrite(bus, 0x2000029b000ULL, 0x14, 4, 0x12345678ULL) == 0);
        assert(reference.last.address == 0x2000029b014ULL && reference.last.value == 0x12345678ULL);
        assert(r8MmioRead(bus, UINT64_MAX, 1, 4, mmioOut) == -EINVAL && mmioOut == 0);
        assert(r8MmioWrite(bus, UINT64_MAX, 1, 4, 0) == -EINVAL);
        return 0;
    }) == 0);
    struct FakeEc final : R8EcTransport {
        int stops = 0, starts = 0, startRc = 0;
        int readEcRamByte(std::uint8_t, std::uint8_t, std::uint8_t &out) override { out = 0; return 0; }
        int writeEcRamByte(std::uint8_t, std::uint8_t, std::uint8_t) override { return 0; }
        int readEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override { out = 0; return 0; }
        int writeEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t) override { return 0; }
        int stopEc() override { ++stops; return 0; }
        int startEc() override { ++starts; return startRc; }
        int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return 0; }
        int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return 0; }
    } ec;
    ec.startRc = -ETIMEDOUT;
    int resumeErr = 0;
    {
        R8EcArbitrationGuard guard(&ec, &resumeErr);
        assert(guard.held() && guard.acquireError() == 0);
    }
    assert(ec.stops == 1 && ec.starts == 1 && resumeErr == -ETIMEDOUT);
    struct FakeVrm final : R8VrmController {
        R8VrmFamily family() const override { return R8VrmFamily::Vrm1356; }
        std::uint8_t address() const override { return 0x40; }
        int setLoopOrPage(std::uint8_t) override { return 0; }
        R8VrmTransferResult readWord(std::uint16_t) override { return {}; }
        R8VrmTransferResult writeWord(std::uint16_t, std::uint16_t) override { return {}; }
        R8VrmTransferResult readDword(std::uint16_t) override { return {}; }
        R8VrmTransferResult writeDword(std::uint16_t, std::uint32_t) override { return {}; }
        R8VrmTransferResult disableOcp(unsigned) override { return {}; }
        R8VrmTransferResult writeSvidCmd(std::uint8_t page, std::uint8_t cmd, std::uint32_t data) override {
            R8VrmTransferResult res;
            res.rawValue = (std::uint32_t(page) << 16) | (std::uint32_t(cmd) << 8) | (data & 0xffu);
            return res;
        }
    } vrm;
    assert(vrm.writeSvidCmd(0, 0x33, 0).rawValue == 0x3300u);
    const PanelActionTable emptyTable{nullptr, 0};
    assert(findPanelActionInTable(emptyTable, "gpt", "none") == nullptr);
}

static void failedOutputsAreDiscarded()
{
    std::unique_ptr<Reference> owner(new Reference);
    auto &reference = *owner;
    HardwareService service(std::move(owner));
    Request r;
    assert(service.execute(r).value == 0xfedcba9876543210ULL);
    for (int error : {-EIO, -EACCES, -ENODEV}) {
        reference.error = error;
        for (bool write : {false, true}) {
            r.write = write; r.value = UINT64_MAX;
            const auto result = service.execute(r);
            assert(result.error == error && result.value == 0);
        }
        const auto result = service.cpuid(7, 1);
        assert(result.error == error);
        for (auto word : result.words) assert(word == 0);
    }
    reference.error = 0; r.write = true; r.value = 0x8877665544332211ULL;
    // The adapter's unrelated value is not a write readback.
    assert(service.execute(r).value == r.value);
}

static void missingBackendIsUnavailable()
{
    HardwareService service{std::unique_ptr<HardwareBackend>()};
    assert(service.execute(Request{}).error == -ENODEV);
    const auto id = service.cpuid(0, 0);
    assert(id.error == -ENODEV);
    for (auto word : id.words) assert(word == 0);
    assert(service.backend(Space::Msr) == Backend::Unavailable);
}

static void ownershipIsReleasedOnce()
{
    struct Owned final : Reference {
        explicit Owned(int &closed) : closed_(closed) {}
        ~Owned() override { ++closed_; }
        int &closed_;
    };
    int closed = 0;
    {
        HardwareService service(std::unique_ptr<HardwareBackend>(new Owned(closed)));
        assert(closed == 0);
        service.execute(Request{});
    }
    assert(closed == 1);
}

static void concurrentCallsShareOneLock()
{
    struct Concurrent final : HardwareBackend {
        mutable std::atomic<int> active{0}, calls{0};
        mutable std::atomic<bool> overlap{false};
        void visit() const {
            if (active.fetch_add(1) != 0) overlap.store(true);
            for (int i = 0; i < 16; ++i) std::this_thread::yield();
            ++calls; --active;
        }
        Reply execute(const Request &) override { visit(); return {}; }
        CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override { visit(); return {}; }
        Backend backend(Space) const override { visit(); return Backend::Module; }
    };
    std::unique_ptr<Concurrent> owner(new Concurrent);
    auto &reference = *owner;
    HardwareService service(std::move(owner));
    std::atomic<bool> start{false};
    std::atomic<int> ready{0};
    std::vector<std::thread> workers;
    for (unsigned worker = 0; worker < 6; ++worker) {
        workers.emplace_back([&, worker] {
            ++ready;
            while (!start.load()) std::this_thread::yield();
            for (unsigned i = 0; i < 90; ++i) {
                switch ((worker + i) % 3) {
                case 0: assert(service.execute(Request{}).error == 0); break;
                case 1: assert(service.cpuid(worker, 0).error == 0); break;
                default: assert(service.backend(Space::Msr) == Backend::Module); break;
                }
            }
        });
    }
    while (ready.load() != 6) std::this_thread::yield();
    start.store(true);
    for (auto &worker : workers) worker.join();
    assert(reference.calls.load() == 540 && reference.active.load() == 0 && !reference.overlap.load());
}

static void replacementWaitsAndHonorsCancellation()
{
    struct Busy final : Reference {
        std::atomic<bool> &entered, &released;
        Busy(std::atomic<bool> &e, std::atomic<bool> &r) : entered(e), released(r) {}
        Reply execute(const Request &r) override {
            entered.store(true);
            while (!released.load()) std::this_thread::yield();
            return Reference::execute(r);
        }
    };
    std::atomic<bool> entered{false}, released{false}, cancelled{false}, replacing{false};
    HardwareService service(std::unique_ptr<HardwareBackend>(new Busy(entered, released)));
    std::thread reading([&] { assert(service.execute(Request{}).value == 0xfedcba9876543210ULL); });
    while (!entered.load()) std::this_thread::yield();
    bool installed = true;
    std::thread replacement([&] {
        replacing.store(true);
        installed = service.replaceBackend(std::unique_ptr<HardwareBackend>(), &cancelled);
    });
    while (!replacing.load()) std::this_thread::yield();
    cancelled.store(true); released.store(true);
    reading.join(); replacement.join();
    assert(!installed && service.backend(Space::Msr) == Backend::Module);
    cancelled.store(false);
    assert(service.replaceBackend(std::unique_ptr<HardwareBackend>(), &cancelled));
    assert(service.execute(Request{}).error == -ENODEV);
}

int main()
{
    invalidRequestsDoNotReachBackend();
    validRequestsRetainAllFields();
    failedOutputsAreDiscarded();
    missingBackendIsUnavailable();
    ownershipIsReleasedOnce();
    concurrentCallsShareOneLock();
    replacementWaitsAndHonorsCancellation();
    std::cout << "hardware core: 7 scenario groups passed\n";
}
