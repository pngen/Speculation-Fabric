// Regression tests of the engine: authority, limits, saved state.
#include "sf_test.hpp"
#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include "speculation_fabric/core/cpu_proposer.hpp"
#include "speculation_fabric/core/cpu_verifier.hpp"
#include "speculation_fabric/core/fabric.hpp"
#include "speculation_fabric/core/persistence.hpp"

using namespace speculation_fabric;

namespace {

// The CPU proposer with a hook that runs while the engine waits for it.
struct HookProposer final : ProposalExecutor {
    CpuProposerExecutor good, bad;
    std::atomic<bool> aligned{true};
    std::function<void()> hook;

    static CpuProposerConfig config(std::uint32_t aligned_tokens) {
        CpuProposerConfig c;
        c.aligned_tokens = aligned_tokens;
        return c;
    }
    HookProposer() : good(config(64)), bad(config(0)) {}
    ExecutorIdentity identity() const override { return good.identity(); }
    ExecutorKind kind() const noexcept override { return good.kind(); }
    Result<ProposalResult> propose(const ProposalInput& in) override {
        if (hook) hook();
        return aligned ? good.propose(in) : bad.propose(in);
    }
};

ModelIdentity model() {
    ModelIdentity m;
    m.model = ModelId{101};
    m.revision = Revision{1};
    m.tokenizer.id = TokenizerId{9};
    m.tokenizer.name = "cpu-tok";
    m.tokenizer.vocab_size = 4096;
    m.executor.kind = ExecutorKind::CPU;
    m.executor.protocol_version = 1;
    m.name = "cpu-model";
    return m;
}

SpeculationRequest request(std::uint64_t id, std::uint32_t depth = 4, std::uint32_t branches = 1) {
    SpeculationRequest r;
    r.id = RequestId{id};
    r.sequence = SequenceId{id + 1};
    r.tenant = TenantId{1};
    r.draft_model = r.target_model = model();
    r.pair_key.proposer = r.draft_model;
    r.pair_key.verifier = r.target_model;
    r.pair_key.protocol_version = 1;
    r.policy.max_depth = depth;
    r.policy.max_branches = branches;
    r.policy.adaptive_depth_enabled = false;
    return r;
}

struct Engine {
    std::shared_ptr<HookProposer> proposer = std::make_shared<HookProposer>();
    std::unique_ptr<SpeculationFabric> fabric;

    explicit Engine(const std::function<void(SpeculationFabric::Config&)>& change = {}) {
        SpeculationFabric::Config c;
        c.proposer = proposer;
        c.verifier = std::make_shared<CpuVerifierExecutor>();
        c.policy.max_depth = 8;
        c.policy.max_branches = 4;
        c.policy.adaptive_depth_enabled = false;
        if (change) change(c);
        fabric = std::make_unique<SpeculationFabric>(c);
    }
    SpeculationFabric* operator->() const { return fabric.get(); }
    std::uint64_t length(std::uint64_t id) const { return fabric->authoritative_length(RequestId{id}).value(); }
    // The tokens one cycle proposed; 0 when the policy refused to speculate.
    std::uint32_t cycle(std::uint64_t id) const {
        const auto o = fabric->run_cycle(RequestId{id});
        return o.has_value() ? o.value().proposed_tokens : 0;
    }
};

struct Folder {
    std::filesystem::path path;
    explicit Folder(const char* name) : path(std::filesystem::temp_directory_path() / name) {
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~Folder() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

}  // namespace

SF_TEST_FN(work_from_before_an_epoch_roll_commits_nothing) {
    Engine e;
    SF_CHECK(e->submit(request(1)).has_value());
    e.proposer->hook = [&] { e->roll_epoch(); };
    const auto stale = e->run_cycle(RequestId{1});
    SF_CHECK(stale.is_error() || !stale.value().committed());
    SF_CHECK_EQ(e.length(1), 0u);
    e.proposer->hook = nullptr;
    SF_CHECK_EQ(e.cycle(1), 4u);
    SF_CHECK_EQ(e.length(1), 4u);
}

SF_TEST_FN(a_saved_request_continues_after_a_restart) {
    Folder folder("sf_regression_state");
    const auto store = std::make_shared<FileStore>((folder.path / "state.bin").string());
    const auto with_store = [&](SpeculationFabric::Config& c) { c.persistence = store; };
    CoordinatorEpoch before;
    {
        Engine e(with_store);
        SF_CHECK(e->submit(request(1)).has_value());
        SF_CHECK(e->submit(request(2)).has_value());
        SF_CHECK_EQ(e.cycle(1), 4u);
        SF_CHECK_EQ(e.cycle(1), 4u);
        SF_CHECK(e->save().has_value());
        before = e->epoch();
    }
    Engine e(with_store);
    SF_CHECK(e->recover().has_value());
    SF_CHECK(before < e->epoch());
    auto other = request(1);
    other.prefix = {1, 2, 3};
    SF_CHECK(e->submit(other).is_error());          // not the request that was saved
    SF_CHECK(e->save().has_value());                // state that nobody submitted again is kept
    SF_CHECK(e->submit(request(1)).has_value());
    SF_CHECK_EQ(e.length(1), 8u);
    SF_CHECK_EQ(e.cycle(1), 4u);
    SF_CHECK_EQ(e.length(1), 12u);
    SF_CHECK(e->recover().is_error());              // too late: requests are running
    SF_CHECK(Engine()->save().is_error());          // no store
}

SF_TEST_FN(the_store_tells_a_missing_state_from_an_unreadable_one) {
    Folder folder("sf_regression_store");
    FileStore missing((folder.path / "none.bin").string());
    SF_CHECK(missing.load().is_error());
    SF_CHECK(missing.load().error_code() == ErrorCode::not_found);
    FileStore blocked(folder.path.string());        // a folder, not a file
    SF_CHECK(blocked.load().is_error());
    SF_CHECK(blocked.load().error_code() != ErrorCode::not_found);
    FileStore store((folder.path / "state.bin").string());
    SF_CHECK(store.save(std::string(100, 'a')).has_value());
    SF_CHECK(store.save("b").has_value());
    SF_CHECK_EQ(store.load().value(), std::string("b"));
    std::filesystem::create_directory(folder.path / "taken");
    SF_CHECK(FileStore((folder.path / "taken").string()).save("c").is_error());
    std::size_t files = 0;
    for (const auto& f : std::filesystem::directory_iterator(folder.path)) files += f.is_regular_file();
    SF_CHECK_EQ(files, 1u);                         // no temporary file is left
}

SF_TEST_FN(a_failed_executor_leaves_nothing_reserved) {
    Engine e;
    SF_CHECK(e->submit(request(1)).has_value());
    e.proposer->hook = [] { throw std::runtime_error("proposer"); };
    bool thrown = false;
    try { (void)e->run_cycle(RequestId{1}); } catch (const std::runtime_error&) { thrown = true; }
    SF_CHECK(thrown);
    e.proposer->hook = [&] { (void)e->cancel(RequestId{2}, "while it runs"); };
    SF_CHECK(e->submit(request(2)).has_value());
    (void)e->run_cycle(RequestId{2});
    SF_CHECK_EQ(e.length(2), 0u);
    const auto s = e->snapshot();
    SF_CHECK_EQ(s.active_reservations, 0u);
    SF_CHECK_EQ(s.active_branches, 0u);
    SF_CHECK_EQ(s.active_requests, 1u);
    SF_CHECK_EQ(e->stats().slots_outstanding, 0u);
    e.proposer->hook = nullptr;
    SF_CHECK_EQ(e.cycle(1), 4u);
}

SF_TEST_FN(the_tighter_policy_holds) {
    Engine e;
    SF_CHECK(e->submit(request(1, 2)).has_value());
    SF_CHECK_EQ(e.cycle(1), 2u);                    // the request asks for less than the engine allows
    auto off = request(2);
    off.policy.speculating_enabled = false;
    SF_CHECK(e->submit(off).has_value());
    SF_CHECK_EQ(e.cycle(2), 0u);
    auto small = request(3);
    small.policy.max_proposer_memory_budget = 64;   // one token
    SF_CHECK(e->submit(small).has_value());
    SF_CHECK_EQ(e.length(3), 0u);
    const auto o = e->run_cycle(RequestId{3});
    SF_CHECK(o.has_value() && o.value().outcome == CycleOutcomeKind::ProposalRetryableFailure);
}

SF_TEST_FN(the_branch_limit_of_a_tenant_holds) {
    Engine e([](SpeculationFabric::Config& c) { c.policy.tenant_max_concurrent_branches = 3; });
    SF_CHECK(e->submit(request(1, 2, 2)).has_value());
    SF_CHECK(e->submit(request(2, 2, 4)).has_value());
    std::size_t inner = 0;
    bool first = true;
    e.proposer->hook = [&] {
        if (!first) return;
        first = false;                              // two branches of request 1 are in flight
        (void)e->run_cycle(RequestId{2});
        inner = e->branches(RequestId{2}).value().size();
    };
    SF_CHECK_EQ(e.cycle(1), 2u);
    SF_CHECK_EQ(inner, 1u);                         // one of three was left
    e.proposer->hook = nullptr;
    SF_CHECK_EQ(e.cycle(2), 2u);
}

SF_TEST_FN(speculation_comes_back_when_it_pays_again) {
    Engine e([](SpeculationFabric::Config& c) {
        c.policy.min_economic_acceptance_ratio = 0.5;
        c.policy.adaptive_window = 4;
    });
    SF_CHECK(e->submit(request(1)).has_value());
    e.proposer->aligned = false;
    int refused = 0;
    for (int i = 0; i < 20; ++i) refused += e.cycle(1) == 0;
    SF_CHECK(refused > 10);
    e.proposer->aligned = true;
    int ran = 0;
    for (int i = 0; i < 100; ++i) ran += e.cycle(1) != 0;
    SF_CHECK(ran > 50);
}

SF_TEST_FN(ended_requests_are_forgotten) {
    Engine e;
    for (std::uint64_t id = 1; id <= 10100; ++id) {
        SF_CHECK(e->submit(request(id)).has_value());
        SF_CHECK((id % 2 ? e->complete(RequestId{id}) : e->cancel(RequestId{id}, "done")).has_value());
    }
    SF_CHECK(e->authoritative_length(RequestId{1}).is_error());
    SF_CHECK(e->authoritative_length(RequestId{10100}).has_value());
    SF_CHECK_EQ(e->snapshot().active_requests, 0u);
}

SF_TEST_FN(cycles_of_one_request_at_the_same_time_commit_once) {
    Engine e([](SpeculationFabric::Config& c) {
        c.policy.max_concurrent_proposals_per_sequence = 0;
        c.policy.max_outstanding_speculative_work = 0;
    });
    auto r = request(1, 2);
    r.policy.max_concurrent_proposals_per_sequence = 0;
    r.policy.max_outstanding_speculative_work = 0;
    SF_CHECK(e->submit(r).has_value());
    std::atomic<std::uint64_t> committed{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < 50; ++i) {
                const auto o = e->run_cycle(RequestId{1});
                if (o.has_value() && o.value().committed()) committed += o.value().commit.committed_tokens;
            }
        });
    }
    for (auto& t : threads) t.join();
    SF_CHECK_EQ(e.length(1), committed.load());
    std::set<std::uint64_t> ids;
    const auto proposals = e->proposals(RequestId{1}).value();
    for (const auto& p : proposals) ids.insert(p.id.get());
    SF_CHECK_EQ(ids.size(), proposals.size());
    SF_CHECK_EQ(e->stats().slots_outstanding, 0u);
}
