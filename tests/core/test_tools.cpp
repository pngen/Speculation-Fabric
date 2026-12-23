// Regression tests of the coordinator, the workers and the command-line tool as processes.
#include "sf_test.hpp"
#include <chrono>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "../../tools/sockutil.h"
#include "../../tools/distmsg.h"

namespace d = spec_fabric::dist;

namespace {

struct Process {
    HANDLE handle = nullptr;
    explicit Process(std::string command) {
        STARTUPINFOA si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (CreateProcessA(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            handle = pi.hProcess;
        }
    }
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;
    ~Process() { kill(); }
    int wait() const {
        DWORD code = 0xFFFFFFFF;
        WaitForSingleObject(handle, INFINITE);
        GetExitCodeProcess(handle, &code);
        return static_cast<int>(code);
    }
    void kill() {
        if (!handle) return;
        TerminateProcess(handle, 99);
        WaitForSingleObject(handle, INFINITE);
        CloseHandle(handle);
        handle = nullptr;
    }
};

std::string quoted(const char* path) { return "\"" + std::string(path) + "\""; }
int sf(const std::string& arguments) { return Process(quoted(SF_CLI) + " " + arguments).wait(); }

std::uint16_t free_port() {
    const SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int n = sizeof(a);
    ::bind(s, reinterpret_cast<sockaddr*>(&a), n);
    ::getsockname(s, reinterpret_cast<sockaddr*>(&a), &n);
    closesocket(s);
    return ntohs(a.sin_port);
}

int connected(std::uint16_t port) {
    for (;;) {   // the coordinator is starting
        std::string err;
        const int fd = sfsock::connect_port("127.0.0.1", port, err);
        if (fd >= 0) return fd;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

struct Cluster {
    std::uint16_t port;
    Process coordinator;
    int silent;   // a client that says nothing, ever
    Process proposer, verifier;
    int fd;

    static std::string worker(std::uint16_t p, const char* role) {
        return quoted(SF_WORKER) + " 127.0.0.1 " + std::to_string(p) + " " + role;
    }
    static std::uint16_t started() { sfsock::init(); return free_port(); }
    explicit Cluster(bool with_silent_client = false)
        : port(started()), coordinator(quoted(SF_COORDINATOR) + " " + std::to_string(port)),
          silent(with_silent_client ? connected(port) : -1),
          proposer(worker(port, "proposer")), verifier(worker(port, "verifier")), fd(connected(port)) {
        d::Message hello;
        hello.type = d::Msg::Hello;
        hello.u64_fields = {1};
        hello.u32_fields = {d::kRoleDriver};
        sfsock::send_frame(fd, d::encode(hello).value());
    }
    ~Cluster() {
        if (silent >= 0) closesocket((SOCKET)silent);
        closesocket((SOCKET)fd);
    }

    d::Message ask(d::Msg type, std::vector<std::uint64_t> u64s, std::vector<std::uint32_t> u32s, std::string body = {}) {
        d::Message m;
        m.type = type;
        m.u64_fields = std::move(u64s);
        m.u32_fields = std::move(u32s);
        m.body = std::move(body);
        std::vector<std::uint8_t> answer;
        if (!sfsock::send_frame(fd, d::encode(m).value()) || !sfsock::recv_frame(fd, answer)) return {};
        const auto decoded = d::decode(answer);
        return decoded.has_value() ? decoded.value() : d::Message{};
    }
    d::Message submit(std::uint64_t id, std::uint32_t depth = 4, std::uint32_t branches = 1) {
        return ask(d::Msg::SubmitRequest, {id}, {depth, branches, depth});
    }
    bool commits(std::uint64_t id) {
        const auto r = submit(id);
        return r.type == d::Msg::Commit && r.u64_fields.size() > 2 && r.u64_fields[2] == 4;
    }
};

}  // namespace

SF_TEST_FN(the_coordinator_answers_every_message) {
    Cluster c(true);
    SF_CHECK(c.commits(1));
    SF_CHECK(c.submit(2, 0).type == d::Msg::Reject);
    SF_CHECK(c.submit(2, d::kMaxDepth + 1).type == d::Msg::Reject);
    SF_CHECK(c.submit(2, 4, d::kMaxBranches + 1).type == d::Msg::Reject);
    SF_CHECK(c.submit(2, d::kMaxDepth).type == d::Msg::Commit);
    SF_CHECK(c.ask(d::Msg::SubmitRequest, {}, {}).type == d::Msg::Reject);
    SF_CHECK(c.ask(d::Msg::ProposalResult, {1}, {}).type == d::Msg::Reject);
    SF_CHECK(c.ask(d::Msg::Info, {}, {}, "no such command").type == d::Msg::Reject);
    SF_CHECK(c.ask(d::Msg::VerificationResult, {}, {}).type == d::Msg::Reject);
    SF_CHECK(c.submit(1).type == d::Msg::Reject);   // committed progress is kept
    SF_CHECK(c.ask(d::Msg::Info, {}, {}, "status").body.find("4") != std::string::npos);
    SF_CHECK(c.ask(d::Msg::Info, {}, {}, "rollEpoch").type == d::Msg::Info);
    SF_CHECK(c.commits(3));
    // The port has one coordinator.
    SF_CHECK(Process(quoted(SF_COORDINATOR) + " " + std::to_string(c.port)).wait() != 0);
}

SF_TEST_FN(work_goes_on_after_a_worker_is_replaced) {
    Cluster c;
    SF_CHECK(c.commits(1));
    c.proposer.kill();
    SF_CHECK(c.submit(2).type == d::Msg::Reject);
    Process second(Cluster::worker(c.port, "proposer"));
    while (!c.commits(2)) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    c.verifier.kill();
    SF_CHECK(c.submit(3).type == d::Msg::Reject);
    Process third(Cluster::worker(c.port, "verifier"));
    while (!c.commits(3)) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    SF_CHECK(c.submit(1).type == d::Msg::Reject);
}

SF_TEST_FN(the_command_line_reports_failures) {
    SF_CHECK_EQ(sf("submit --depth 5 --aligned 5 --id 100"), 0);
    SF_CHECK_EQ(sf("recover --depth 5"), 0);
    SF_CHECK_EQ(sf("submit --depth x"), 2);
    SF_CHECK_EQ(sf("submit --depth 5x"), 2);
    SF_CHECK_EQ(sf("submit --depth"), 2);
    SF_CHECK_EQ(sf("submit --deep 5"), 2);
    SF_CHECK_EQ(sf("bench --requests -1"), 2);
    SF_CHECK(sf("no-such-command") != 0);
    SF_CHECK(Process(quoted(SF_COORDINATOR) + " 70000").wait() != 0);
}
