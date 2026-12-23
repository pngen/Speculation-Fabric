// Speculation Fabric — runtime implementation.
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include "speculation_fabric/core/fabric.hpp"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <sstream>

#include "speculation_fabric/core/persistence.hpp"

namespace speculation_fabric {

namespace {
std::string json_escape(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (char c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\t': out += "\\t"; break;
            default: out += c;
        }
    }
    return out;
}

// Ended requests and finished proposals that stay readable.
constexpr std::size_t kMaxEndedRequests = 10000;
constexpr std::size_t kMaxProposalHistory = 1024;
// While the acceptance economics refuse speculation, one cycle in this many
// runs anyway: without new results the ratio could never recover.
constexpr std::uint32_t kEconomicProbeInterval = 8;

// The tighter of two limits; zero means no limit.
template <class T>
T tighter(T a, T b) {
    return a == 0 ? b : (b == 0 ? a : std::min(a, b));
}

// The limits of one request: the engine's policy, tightened by the request's.
ProposalPolicy effective_policy(ProposalPolicy p, const ProposalPolicy& r) {
    p.max_depth = std::min(p.max_depth, r.max_depth);
    p.max_branches = std::min(p.max_branches, r.max_branches);
    p.latency_class = std::min(p.latency_class, r.latency_class);
    p.speculating_enabled = p.speculating_enabled && r.speculating_enabled;
    p.max_concurrent_proposals_per_sequence = tighter(p.max_concurrent_proposals_per_sequence,
                                                      r.max_concurrent_proposals_per_sequence);
    p.max_outstanding_speculative_work =
        tighter(p.max_outstanding_speculative_work, r.max_outstanding_speculative_work);
    p.max_proposer_compute_budget =
        tighter(p.max_proposer_compute_budget, r.max_proposer_compute_budget);
    p.max_proposer_memory_budget =
        tighter(p.max_proposer_memory_budget, r.max_proposer_memory_budget);
    p.tenant_max_speculative_budget_ns =
        tighter(p.tenant_max_speculative_budget_ns, r.tenant_max_speculative_budget_ns);
    p.tenant_max_concurrent_branches =
        tighter(p.tenant_max_concurrent_branches, r.tenant_max_concurrent_branches);
    p.min_economic_acceptance_ratio =
        std::max(p.min_economic_acceptance_ratio, r.min_economic_acceptance_ratio);
    return p;
}
}  // namespace

// ---------------------------------------------------------------------------
// Scheduler
// ---------------------------------------------------------------------------
ProposalPlan SpeculationScheduler::plan_proposal(const SpeculationRequest& req,
                                                 AuthGeneration auth_generation,
                                                 std::uint32_t available_depth_headroom,
                                                 std::uint32_t available_memory_headroom,
                                                 double verifier_saturation,
                                                 ProposalRationale& rationale) const {
    const ProposalPolicy policy = effective_policy(policy_, req.policy);
    ProposalPlan plan;
    plan.request = req.id;
    plan.sequence = req.sequence;
    plan.attempt = AttemptId{};
    plan.depth = policy.max_depth;
    if (policy.latency_class == LatencyClass::Interactive) {
        plan.depth = std::min(2u, policy.max_depth);
    }
    if (available_depth_headroom != 0) {
        plan.depth = std::min(plan.depth, available_depth_headroom);
    }
    if (policy.adaptive_depth_enabled) {
        plan.depth = std::min(plan.depth,
                              adaptive_.choose_depth(policy, available_memory_headroom,
                                                     verifier_saturation));
    }
    plan.depth = std::max(1u, plan.depth);
    plan.branch_count = std::max(1u, policy.max_branches);
    if (policy.tenant_max_concurrent_branches != 0) {
        plan.branch_count = std::min(plan.branch_count, policy.tenant_max_concurrent_branches);
    }
    plan.proposer = req.draft_model;
    plan.dispatch = DispatchId{req.id.get() * 0x100000001B3ULL ^
                               auth_generation.get() * 0x9E3779B97F4A7C15ULL};
    rationale.depth = plan.depth;
    rationale.branch_count = plan.branch_count;
    rationale.depth_reason =
        policy.adaptive_depth_enabled
            ? std::string("adaptive depth ") + std::to_string(plan.depth) +
                  " from acceptance history"
            : std::string("fixed policy depth ") + std::to_string(plan.depth);
    rationale.branch_reason =
        "branch count " + std::to_string(plan.branch_count) + " from policy";
    rationale.proposer_reason = "draft model " + req.draft_model.name;
    rationale.verifier_reason = "target model " + req.target_model.name;
    plan.rationale = rationale.depth_reason + "; " + rationale.proposer_reason;
    return plan;
}

BackpressureDecision SpeculationScheduler::check_backpressure(
    const SpeculationRequest& req, std::uint32_t active_branches,
    std::uint32_t outstanding_speculative, std::uint64_t memory_headroom,
    double acceptance_ratio) const {
    const ProposalPolicy policy = effective_policy(policy_, req.policy);
    if (!policy.speculating_enabled) {
        return BackpressureDecision::deny(BackpressureReason::None,
                                          "speculation disabled by policy");
    }
    const std::uint32_t max_outstanding =
        tighter(policy.max_outstanding_speculative_work,
                policy.max_concurrent_proposals_per_sequence);
    if (max_outstanding != 0 && outstanding_speculative >= max_outstanding) {
        return BackpressureDecision::deny(BackpressureReason::OutstandingLimit,
                                          "outstanding speculative work limit");
    }
    if (policy.tenant_max_concurrent_branches != 0 &&
        active_branches >= policy.tenant_max_concurrent_branches) {
        return BackpressureDecision::deny(BackpressureReason::BranchLimit,
                                          "tenant branch limit");
    }
    if (memory_headroom == 0) {
        return BackpressureDecision::deny(BackpressureReason::MemoryHeadroom,
                                          "no memory headroom");
    }
    if (policy.min_economic_acceptance_ratio > 0.0 &&
        acceptance_ratio < policy.min_economic_acceptance_ratio) {
        return BackpressureDecision::deny(BackpressureReason::EconomicsBelowThreshold,
                                          "acceptance economics below threshold");
    }
    return BackpressureDecision::allow();
}

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------
struct SpeculationFabric::Impl {
    explicit Impl(SpeculationFabric::Config cfg)
        : cfg(std::move(cfg)), scheduler(std::make_shared<SpeculationScheduler>(cfg.policy)) {}

    SpeculationFabric::Config cfg;
    std::shared_ptr<SpeculationScheduler> scheduler;

    mutable std::mutex mtx;

    struct RequestState {
        SpeculationRequest req;
        AttemptId attempt;
        CoordinatorEpoch epoch;
        AuthGeneration auth_gen;
        StateRef auth_state;
        StateGeneration auth_state_gen;
        std::vector<std::uint32_t> committed;
        std::vector<Branch> branches;
        std::vector<Proposal> proposals;
        std::vector<Reservation> reservations;
        SpeculativeStateMachine cycle;
        bool cancelled{false};
        bool terminal{false};
        std::uint64_t started_cycles{0};
        std::uint64_t next_proposal{0};
        std::uint32_t in_flight{0};        // cycles between dispatch and outcome
        std::uint32_t retry_count{0};
        std::deque<Event> events;
    };

    struct TenantUse {
        std::uint32_t branches{0};         // in flight
        std::uint64_t work_ns{0};          // measured, kept while a budget applies
    };

    std::map<RequestId, RequestState> requests;
    std::map<TenantId, TenantUse> tenants;
    std::deque<RequestId> ended;           // oldest first
    std::map<RequestId, PersistedRequest> recovered;   // read, not submitted yet
    std::uint64_t next_dispatch{0};
    std::uint64_t next_reservation{0};
    std::uint32_t economic_refusals{0};
    std::mutex save_order;
    Stats stats;
    std::deque<Event> global_events;
    // Monotonic source of event identities. The bounded history drops old
    // events, so its size cannot be used to derive a unique id.
    std::uint64_t next_event_id{0};

    void push_event(RequestId id, const std::string& type, const std::string& detail,
                    const std::string& json) {
        const std::uint64_t now = cfg.clock->monotonic_ns();
        Event e;
        e.id = EventId{++next_event_id};
        e.timestamp_ns = now;
        e.request = id;
        e.type = type;
        e.detail = detail;
        e.json = json;
        global_events.push_back(e);
        if (global_events.size() > 2000) global_events.pop_front();
        auto it = requests.find(id);
        if (it != requests.end()) {
            it->second.events.push_back(e);
            if (it->second.events.size() > 512) it->second.events.pop_front();
        }
    }

    Result<void> check_authority(const RequestState& rs, CoordinatorEpoch epoch,
                                 AttemptId attempt, AuthGeneration base_gen,
                                 std::uint64_t prop_gen) {
        if (rs.terminal) {
            return Result<void>::err(ErrorCode::completion_after_terminal,
                                     "request is terminal");
        }
        if (rs.cancelled) {
            return Result<void>::err(ErrorCode::completion_after_cancellation,
                                     "request was cancelled");
        }
        if (epoch != rs.epoch) {
            ++stats.stale_rejections_by_epoch;
            return Result<void>::err(ErrorCode::stale_epoch, "message epoch is stale");
        }
        if (attempt != rs.attempt) {
            ++stats.stale_rejections_by_attempt;
            return Result<void>::err(ErrorCode::stale_attempt,
                                     "message belongs to an obsolete attempt");
        }
        if (base_gen != rs.auth_gen) {
            ++stats.stale_rejections_by_generation;
            return Result<void>::err(ErrorCode::wrong_base_generation,
                                     "message targets a different authoritative base");
        }
        if (prop_gen != 0) {
            for (const auto& p : rs.proposals) {
                if (p.generation.get() == prop_gen) {
                    return Result<void>::ok();
                }
            }
            ++stats.stale_rejections_by_generation;
            return Result<void>::err(ErrorCode::stale_proposal_generation,
                                     "proposal generation is stale");
        }
        return Result<void>::ok();
    }

    std::uint64_t active_reservation_bytes(const RequestState& rs) const {
        std::uint64_t total = 0;
        for (const auto& r : rs.reservations) {
            if (r.is_active()) total += r.bytes;
        }
        return total;
    }

    // Remembers an ended request for a while; the oldest one is forgotten.
    void end_request(RequestId id) {
        ended.push_back(id);
        if (ended.size() > kMaxEndedRequests) {
            requests.erase(ended.front());
            ended.pop_front();
        }
    }

    // The accounting of one dispatched cycle: its reservation, its branches and
    // its place among the work in flight. The destructor ends it on every path,
    // an exception from an executor included.
    struct Flight {
        Impl& impl;
        RequestId request;
        TenantId tenant{};
        std::uint32_t branches{0};
        ReservationId reservation{};
        bool started{false};

        Flight(Impl& i, RequestId id) : impl(i), request(id) {}
        Flight(const Flight&) = delete;
        Flight& operator=(const Flight&) = delete;

        // With the lock held.
        void start(RequestState& rs, std::uint32_t branch_count) {
            tenant = rs.req.tenant;
            branches = branch_count;
            reservation = ReservationId{++impl.next_reservation};
            Reservation r;
            r.id = reservation;
            r.state = ReservationState::Reserved;
            r.purpose = StateOwner::Proposal;
            r.request = request;
            rs.reservations.push_back(std::move(r));
            impl.tenants[tenant].branches += branches;
            ++rs.in_flight;
            started = true;
        }
        // With the lock held: a proposer returned speculative state.
        void used(RequestState& rs, std::uint64_t bytes) const {
            for (auto& r : rs.reservations) {
                if (r.id != reservation || !r.is_active()) continue;
                r.state = ReservationState::Used;
                r.bytes += bytes;
            }
        }
        // With the lock held: true once, when the reservation was still active.
        bool release(RequestState& rs) const {
            for (auto& r : rs.reservations) {
                if (r.id != reservation || !r.is_active()) continue;
                r.state = ReservationState::Released;
                return true;
            }
            return false;
        }
        ~Flight() {
            if (!started) return;
            std::lock_guard<std::mutex> g(impl.mtx);
            const auto t = impl.tenants.find(tenant);
            if (t != impl.tenants.end()) {
                t->second.branches -= branches;
                if (t->second.branches == 0 && t->second.work_ns == 0) impl.tenants.erase(t);
            }
            const auto it = impl.requests.find(request);
            if (it == impl.requests.end()) return;
            RequestState& rs = it->second;
            std::erase_if(rs.reservations,
                          [&](const Reservation& r) { return r.id == reservation; });
            if (--rs.in_flight == 0 && !rs.terminal && !rs.cancelled) {
                rs.cycle = SpeculativeStateMachine(SpeculativePhase::Ready);
            }
        }
    };
};

SpeculationFabric::SpeculationFabric(Config cfg)
    : cfg_(std::move(cfg)),
      impl_(std::make_unique<Impl>(cfg_)),
      scheduler_(std::make_shared<SpeculationScheduler>(cfg_.policy)) {}

SpeculationFabric::~SpeculationFabric() = default;

Result<void> SpeculationFabric::submit(const SpeculationRequest& req) {
    std::lock_guard<std::mutex> g(impl_->mtx);
    if (impl_->requests.find(req.id) != impl_->requests.end()) {
        // A duplicate RequestId is a duplicate submission and is rejected;
        // it is never silently treated as an overwrite. Registration is
        // decided by presence in the registry, so it holds for every id value.
        return Result<void>::err(ErrorCode::already_exists,
                                 "request id already registered");
    }
    const auto saved = impl_->recovered.find(req.id);
    if (saved != impl_->recovered.end()) {
        const auto& tokens = saved->second.committed;
        if (saved->second.sequence != req.sequence || req.prefix.size() > tokens.size() ||
            !std::equal(req.prefix.begin(), req.prefix.end(), tokens.begin())) {
            return Result<void>::err(ErrorCode::invalid_request,
                                     "request does not match its recovered state");
        }
    }
    auto& rs = impl_->requests[req.id];
    rs.req = req;
    rs.attempt = AttemptId{1};
    rs.epoch = cfg_.epoch;
    rs.auth_gen = AuthGeneration{0};
    rs.auth_state = StateRef{StateId{req.sequence.get() * 0x9E3779B97F4A7C15ULL},
                             StateGeneration{0}};
    rs.auth_state_gen = StateGeneration{0};
    rs.committed = req.prefix;
    rs.terminal = false;
    rs.cancelled = false;
    rs.cycle = SpeculativeStateMachine(SpeculativePhase::Ready);
    if (saved != impl_->recovered.end()) {
        // Work of the attempt before the restart is stale.
        rs.attempt = AttemptId{saved->second.attempt.get() + 1};
        rs.auth_gen = saved->second.auth_gen;
        rs.auth_state = saved->second.auth_state;
        rs.auth_state_gen = rs.auth_state.generation;
        rs.committed = std::move(saved->second.committed);
        impl_->recovered.erase(saved);
    }
    ++impl_->stats.requests_eligible_for_speculation;
    impl_->push_event(req.id, "request.submit", "request admitted", "{}");
    return Result<void>::ok();
}

Result<void> SpeculationFabric::cancel(RequestId id, std::string why) {
    std::lock_guard<std::mutex> g(impl_->mtx);
    auto it = impl_->requests.find(id);
    if (it == impl_->requests.end()) {
        return Result<void>::err(ErrorCode::not_found, "unknown request");
    }
    auto& rs = it->second;
    if (rs.cancelled) {
        return Result<void>::ok();  // idempotent
    }
    if (rs.terminal) {
        return Result<void>::err(ErrorCode::already_terminal, "request already terminal");
    }
    rs.cycle = SpeculativeStateMachine(SpeculativePhase::Cancelled);
    // Release all active reservations and retire all active branches.
    for (auto& res : rs.reservations) res.state = ReservationState::Released;
    for (auto& b : rs.branches) b.retired = true;
    rs.cancelled = true;
    ++impl_->stats.cancel_count;
    impl_->push_event(id, "request.cancel", std::move(why), "{}");
    impl_->end_request(id);
    return Result<void>::ok();
}

Result<void> SpeculationFabric::complete(RequestId id) {
    std::lock_guard<std::mutex> g(impl_->mtx);
    auto it = impl_->requests.find(id);
    if (it == impl_->requests.end()) {
        return Result<void>::err(ErrorCode::not_found, "unknown request");
    }
    const bool ended = it->second.terminal || it->second.cancelled;
    it->second.terminal = true;
    it->second.cycle = SpeculativeStateMachine(SpeculativePhase::Terminal);
    impl_->push_event(id, "request.complete", "request terminal", "{}");
    if (!ended) impl_->end_request(id);
    return Result<void>::ok();
}

CoordinatorEpoch SpeculationFabric::epoch() const noexcept {
    std::lock_guard<std::mutex> g(impl_->mtx);
    return cfg_.epoch;
}

void SpeculationFabric::roll_epoch() noexcept {
    std::lock_guard<std::mutex> g(impl_->mtx);
    cfg_.epoch = CoordinatorEpoch{cfg_.epoch.get() + 1};
    for (auto& kv : impl_->requests) kv.second.epoch = cfg_.epoch;
}

Result<void> SpeculationFabric::save() {
    if (!cfg_.persistence) {
        return Result<void>::err(ErrorCode::invalid_state, "no persistence configured");
    }
    std::lock_guard<std::mutex> order(impl_->save_order);
    StateArchive archive;
    {
        std::lock_guard<std::mutex> g(impl_->mtx);
        archive.epoch = cfg_.epoch;
        for (const auto& kv : impl_->requests) {
            const auto& rs = kv.second;
            if (rs.terminal || rs.cancelled) continue;
            archive.requests.push_back(PersistedRequest{kv.first, rs.req.sequence, rs.attempt,
                                                        rs.epoch, rs.auth_gen, rs.auth_state,
                                                        rs.committed});
        }
        // Recovered requests that were not submitted again are still saved.
        for (const auto& kv : impl_->recovered) archive.requests.push_back(kv.second);
    }
    const auto blob = serialize_archive(archive);
    if (blob.is_error()) return Result<void>::err(blob.error_code(), blob.error().message);
    return cfg_.persistence->save(std::string(blob.value().begin(), blob.value().end()));
}

Result<void> SpeculationFabric::recover() {
    if (!cfg_.persistence) {
        return Result<void>::err(ErrorCode::invalid_state, "no persistence configured");
    }
    const auto blob = cfg_.persistence->load();
    if (blob.is_error()) return Result<void>::err(blob.error_code(), blob.error().message);
    auto archive = deserialize_archive(
        std::vector<std::uint8_t>(blob.value().begin(), blob.value().end()));
    if (archive.is_error()) return Result<void>::err(archive.error_code(), archive.error().message);
    std::map<RequestId, PersistedRequest> recovered;
    for (auto& r : archive.value().requests) {
        const RequestId id = r.id;
        if (!recovered.emplace(id, std::move(r)).second) {
            return Result<void>::err(ErrorCode::corrupt, "request saved twice");
        }
    }
    std::lock_guard<std::mutex> g(impl_->mtx);
    if (!impl_->requests.empty()) {
        return Result<void>::err(ErrorCode::invalid_state, "recover before the first submit");
    }
    impl_->recovered = std::move(recovered);
    cfg_.epoch = CoordinatorEpoch{std::max(cfg_.epoch.get(), archive.value().epoch.get()) + 1};
    return Result<void>::ok();
}

Result<std::uint64_t> SpeculationFabric::authoritative_length(RequestId id) const {
    std::lock_guard<std::mutex> g(impl_->mtx);
    auto it = impl_->requests.find(id);
    if (it == impl_->requests.end()) {
        return Result<std::uint64_t>::err(ErrorCode::not_found, "unknown request");
    }
    return Result<std::uint64_t>::ok(it->second.committed.size());
}

Result<std::vector<Proposal>> SpeculationFabric::proposals(RequestId id) const {
    std::lock_guard<std::mutex> g(impl_->mtx);
    auto it = impl_->requests.find(id);
    if (it == impl_->requests.end()) {
        return Result<std::vector<Proposal>>::err(ErrorCode::not_found, "unknown request");
    }
    return Result<std::vector<Proposal>>::ok(it->second.proposals);
}

Result<std::vector<Branch>> SpeculationFabric::branches(RequestId id) const {
    std::lock_guard<std::mutex> g(impl_->mtx);
    auto it = impl_->requests.find(id);
    if (it == impl_->requests.end()) {
        return Result<std::vector<Branch>>::err(ErrorCode::not_found, "unknown request");
    }
    return Result<std::vector<Branch>>::ok(it->second.branches);
}

Stats SpeculationFabric::stats() const {
    std::lock_guard<std::mutex> g(impl_->mtx);
    auto s = impl_->stats;
    s.acceptance_ratio = (s.tokens_proposed == 0)
                             ? 0.0
                             : static_cast<double>(s.tokens_accepted) /
                                   static_cast<double>(s.tokens_proposed);
    s.speculative_reservations_current = 0;
    s.slots_outstanding = 0;
    for (const auto& kv : impl_->requests) {
        s.slots_outstanding += kv.second.in_flight;
        for (const auto& r : kv.second.reservations) {
            if (r.is_active()) ++s.speculative_reservations_current;
        }
    }
    return s;
}

Snapshot SpeculationFabric::snapshot() const {
    std::lock_guard<std::mutex> g(impl_->mtx);
    Snapshot s;
    s.monotonic_ns = cfg_.clock->monotonic_ns();
    s.epoch = cfg_.epoch;
    for (const auto& kv : impl_->requests) {
        if (!kv.second.terminal && !kv.second.cancelled) ++s.active_requests;
        for (const auto& b : kv.second.branches) {
            if (b.is_active()) ++s.active_branches;
        }
        s.active_proposals += kv.second.proposals.size();
        for (const auto& r : kv.second.reservations) {
            if (r.is_active()) ++s.active_reservations;
        }
        s.summaries.push_back("seq=" + kv.second.req.sequence.str() +
                              " len=" + std::to_string(kv.second.committed.size()));
    }
    return s;
}

std::vector<Event> SpeculationFabric::events(RequestId id) const {
    std::lock_guard<std::mutex> g(impl_->mtx);
    auto it = impl_->requests.find(id);
    if (it == impl_->requests.end()) {
        return {};
    }
    return std::vector<Event>(it->second.events.begin(), it->second.events.end());
}

void SpeculationFabric::emit_event(RequestId id, const std::string& type,
                                   const std::string& detail, const std::string& json) {
    std::lock_guard<std::mutex> g(impl_->mtx);
    impl_->push_event(id, type, detail, json);
}

Explain SpeculationFabric::explain(RequestId id, const std::string& question) const {
    std::lock_guard<std::mutex> g(impl_->mtx);
    Explain ex;
    ex.question = question;
    auto it = impl_->requests.find(id);
    if (it == impl_->requests.end()) {
        ex.answer_text = "unknown request " + id.str();
        ex.answer_json = "{\"request\":\"unknown\"}";
        return ex;
    }
    const auto& rs = it->second;
    std::ostringstream ss;
    ss << "sequence " << rs.req.sequence.str() << " (request " << id.str()
       << "): authoritative generation " << rs.auth_gen.get()
       << ", committed " << rs.committed.size() << " tokens, attempt "
       << rs.attempt.get() << ", epoch " << rs.epoch.get()
       << ", cycle phase " << to_string(rs.cycle.phase())
       << ", branches " << rs.branches.size() << ", proposals "
       << rs.proposals.size() << ", active reservations "
       << impl_->active_reservation_bytes(rs);
    ex.answer_text = ss.str();
    ex.answer_json =
        "{\"request\":\"" + id.str() + "\",\"gen\":" +
        std::to_string(rs.auth_gen.get()) +
        ",\"len\":" + std::to_string(rs.committed.size()) +
        ",\"phase\":\"" + to_string(rs.cycle.phase()) + "\"}";
    ex.reasons.push_back(ss.str());
    return ex;
}

Result<RollbackResult> SpeculationFabric::rollback(RequestId id, std::string why) {
    std::lock_guard<std::mutex> g(impl_->mtx);
    auto it = impl_->requests.find(id);
    if (it == impl_->requests.end()) {
        return Result<RollbackResult>::err(ErrorCode::not_found, "unknown request");
    }
    auto& rs = it->second;
    RollbackResult rb;
    rb.rejected_tokens = 0;
    for (const auto& p : rs.proposals) {
        if (p.finalized && !p.committed) {
            rb.rejected_tokens += static_cast<std::uint32_t>(p.candidate.size());
        }
    }
    rb.accepted_prefix = static_cast<std::uint32_t>(rs.committed.size());
    rb.restored_generation = rs.auth_gen;
    rb.restored_state = rs.auth_state;
    rb.restored_state_generation = rs.auth_state_gen;
    for (auto& b : rs.branches) {
        if (!b.retired) { b.retired = true; ++rb.retired_branches; }
    }
    for (auto& r : rs.reservations) {
        if (r.is_active()) { r.state = ReservationState::Released; ++rb.released_reservations; }
    }
    rb.success = true;
    rb.detail = std::move(why);
    ++impl_->stats.rollback_count;
    impl_->push_event(id, "request.rollback", rb.detail, "{}");
    return Result<RollbackResult>::ok(rb);
}

Result<AttemptId> SpeculationFabric::retry(RequestId id) {
    std::lock_guard<std::mutex> g(impl_->mtx);
    auto it = impl_->requests.find(id);
    if (it == impl_->requests.end()) {
        return Result<AttemptId>::err(ErrorCode::not_found, "unknown request");
    }
    auto& rs = it->second;
    if (rs.req.max_attempts != 0 && rs.retry_count >= rs.req.max_attempts) {
        return Result<AttemptId>::err(ErrorCode::retryable_failure,
                                      "retry limit reached");
    }
    if (rs.terminal || rs.cancelled) {
        return Result<AttemptId>::err(ErrorCode::invalid_state, "cannot retry a terminal request");
    }
    // A retry uses a NEW attempt identity and restarts from the current
    // authoritative state (committed tokens are preserved).
    rs.attempt = AttemptId{rs.attempt.get() + 1};
    ++rs.retry_count;
    rs.cycle = SpeculativeStateMachine(SpeculativePhase::Ready);
    ++impl_->stats.retry_count;
    impl_->push_event(id, "request.retry", "new attempt " + rs.attempt.str(), "{}");
    return Result<AttemptId>::ok(rs.attempt);
}


Result<CycleOutcome> SpeculationFabric::run_cycle(RequestId id) {
    std::shared_ptr<ProposalExecutor> proposer;
    std::shared_ptr<VerificationExecutor> verifier;
    ProposalPlan plan;
    ProposalRationale rationale;
    std::uint32_t branch_count = 1;
    std::uint32_t depth = 0;
    // The authority this cycle was started under. It is re-validated before
    // anything is committed.
    CoordinatorEpoch cycle_epoch;
    AttemptId cycle_attempt;
    AuthGeneration cycle_base;
    StateRef base_state;
    StateGeneration base_state_gen;
    SequenceId sequence;
    CycleId cycle_id;
    ModelIdentity draft_model;
    ModelIdentity target_model;
    std::uint64_t first_proposal = 0;
    ProposalPolicy limits;
    Impl::Flight flight(*impl_, id);

    // Phase 1: validate + prepare under the lock.
    {
        std::lock_guard<std::mutex> g(impl_->mtx);
        auto it = impl_->requests.find(id);
        if (it == impl_->requests.end()) {
            return Result<CycleOutcome>::err(ErrorCode::not_found, "unknown request");
        }
        auto& rs = it->second;
        if (rs.terminal) {
            auto o = CycleOutcome::make(CycleOutcomeKind::Superseded);
            o.phase = SpeculativePhase::Superseded;
            return Result<CycleOutcome>::ok(o);
        }
        if (rs.cancelled) {
            auto o = CycleOutcome::make(CycleOutcomeKind::Cancelled);
            o.phase = SpeculativePhase::Cancelled;
            return Result<CycleOutcome>::ok(o);
        }
        if (rs.req.deadline_ns && impl_->cfg.clock->monotonic_ns() > *rs.req.deadline_ns) {
            auto o = CycleOutcome::make(CycleOutcomeKind::Expired);
            o.phase = SpeculativePhase::Expired;
            impl_->push_event(id, "cycle.expired", "deadline passed", "{}");
            return Result<CycleOutcome>::ok(o);
        }
        ModelPairCompatibilityKey key{rs.req.draft_model, rs.req.target_model, 1};
        ModelPairCompatibilityDecision compat = evaluate_compatibility(key);
        if (!compat.compatible) {
            auto o = CycleOutcome::make(CycleOutcomeKind::ProposalNonRetryableFailure);
            o.error = ErrorCode::incompatible_model_pair;
            o.summary = "incompatible pair: " +
                        (compat.reasons.empty() ? std::string("unspecified")
                                                : compat.reasons.front().detail);
            impl_->push_event(id, "cycle.incompatible", o.summary, "{}");
            return Result<CycleOutcome>::ok(o);
        }
        limits = effective_policy(impl_->scheduler->policy(), rs.req.policy);
        const auto tenant = impl_->tenants.find(rs.req.tenant);
        const Impl::TenantUse use =
            tenant == impl_->tenants.end() ? Impl::TenantUse{} : tenant->second;
        // Outstanding speculative work is work that has not been resolved yet.
        // Finalized proposals are history: counting them would stop a request
        // from ever speculating again once it had completed enough cycles.
        auto bp = impl_->scheduler->check_backpressure(
            rs.req, use.branches, rs.in_flight, 1,
            impl_->stats.tokens_proposed == 0 ? 1.0
                                              : impl_->scheduler->adaptive().average_ratio());
        if (bp.reason == BackpressureReason::EconomicsBelowThreshold &&
            ++impl_->economic_refusals >= kEconomicProbeInterval) {
            impl_->economic_refusals = 0;
            bp = BackpressureDecision::allow();
        }
        if (!bp.blocked && limits.tenant_max_speculative_budget_ns != 0 &&
            use.work_ns >= limits.tenant_max_speculative_budget_ns) {
            bp = BackpressureDecision::deny(BackpressureReason::TenantBudget,
                                            "tenant speculative budget spent");
        }
        if (bp.blocked) {
            ++impl_->stats.speculation_bypasses;
            auto o = CycleOutcome::make(CycleOutcomeKind::ProposalNonRetryableFailure);
            o.summary = "bypassed: " + bp.detail;
            impl_->push_event(id, "cycle.bypass", bp.detail, "{}");
            return Result<CycleOutcome>::ok(o);
        }

        plan = impl_->scheduler->plan_proposal(rs.req, rs.auth_gen, 0, 0, 0.0,
                                               rationale);
        depth = std::max(1u, plan.depth);
        branch_count = std::max(1u, plan.branch_count);
        if (limits.tenant_max_concurrent_branches != 0) {
            branch_count = std::min(branch_count,
                                    limits.tenant_max_concurrent_branches - use.branches);
        }
        proposer = impl_->cfg.proposer;
        verifier = impl_->cfg.verifier;
        if (!proposer || !verifier) {
            auto o = CycleOutcome::make(CycleOutcomeKind::ProposalNonRetryableFailure);
            o.error = ErrorCode::not_implemented;
            o.summary = "no proposer/verifier executor registered";
            return Result<CycleOutcome>::ok(o);
        }
        cycle_epoch = rs.epoch;
        cycle_attempt = rs.attempt;
        cycle_base = rs.auth_gen;
        base_state = rs.auth_state;
        base_state_gen = rs.auth_state_gen;
        sequence = rs.req.sequence;
        draft_model = rs.req.draft_model;
        target_model = rs.req.target_model;
        cycle_id = CycleId{++rs.started_cycles};
        first_proposal = rs.next_proposal + 1;
        rs.next_proposal += branch_count;
        // Every cycle has its own dispatch authority, also on the same base.
        plan.dispatch = DispatchId{++impl_->next_dispatch};
        flight.start(rs, branch_count);

        (void)rs.cycle.apply(SpeculationEvent::PlanProposal);
        (void)rs.cycle.apply(SpeculationEvent::ReserveProposal);
        (void)rs.cycle.apply(SpeculationEvent::DispatchProposal);
    }

    struct BranchResult {
        ProposalResult pr;
        BranchId branch;
        ProposalProvenance provenance;
    };
    std::vector<BranchResult> proposed;
    for (std::uint32_t b = 0; b < branch_count; ++b) {
        ProposalInput pin;
        pin.base_state = base_state;
        pin.base_generation = cycle_base;
        pin.depth = depth;
        pin.branch_index = b;
        pin.branch_count = branch_count;
        pin.deterministic_seed = id.get() ^ (cycle_attempt.get() * 0x100000001B3ULL);
        pin.compute_budget = limits.max_proposer_compute_budget;
        pin.memory_budget = limits.max_proposer_memory_budget;
        pin.provenance.epoch = cycle_epoch;
        pin.provenance.request = id;
        pin.provenance.sequence = sequence;
        pin.provenance.attempt = cycle_attempt;
        pin.provenance.branch = BranchId{b + 1};
        pin.provenance.cycle = cycle_id;
        pin.provenance.proposer_worker = WorkerId{};
        pin.provenance.proposer_boot = WorkerBootId{};
        pin.provenance.proposer_model = draft_model;
        pin.provenance.base_generation = cycle_base;
        pin.provenance.dispatch = plan.dispatch;
        auto pr = proposer->propose(pin);
        if (pr.is_error()) {
            return Result<CycleOutcome>::err(pr.error_code(), pr.error().message);
        }
        // A proposal that did not succeed carries no candidate, and a candidate
        // that is empty or deeper than the dispatched depth is invalid. Neither
        // is ever verified or committed.
        const ProposalResult& produced = pr.value();
        {
            std::lock_guard<std::mutex> g(impl_->mtx);
            if (limits.tenant_max_speculative_budget_ns != 0) {
                impl_->tenants[flight.tenant].work_ns += produced.execution_measured_ns;
            }
            const auto it = impl_->requests.find(id);
            if (it != impl_->requests.end()) flight.used(it->second, produced.memory_held);
        }
        if (!produced.success() || !produced.candidate) {
            auto o = CycleOutcome::make(produced.retryable()
                                            ? CycleOutcomeKind::ProposalRetryableFailure
                                            : CycleOutcomeKind::ProposalNonRetryableFailure);
            o.error = produced.error != ErrorCode::ok ? produced.error
                                                      : ErrorCode::invalid_proposal;
            o.summary = produced.detail;
            o.depth = depth;
            return Result<CycleOutcome>::ok(o);
        }
        const auto candidate_ok = produced.candidate->validate(depth);
        if (candidate_ok.is_error()) {
            auto o = CycleOutcome::make(CycleOutcomeKind::ProposalNonRetryableFailure);
            o.error = candidate_ok.error_code();
            o.summary = candidate_ok.error().message;
            o.depth = depth;
            return Result<CycleOutcome>::ok(o);
        }
        proposed.push_back(BranchResult{pr.value(), BranchId{b + 1}, pin.provenance});
    }

    std::vector<AcceptanceResult> accepted;
    for (const auto& br : proposed) {
        VerificationInput vin;
        vin.request = id;
        vin.sequence = sequence;
        vin.attempt = cycle_attempt;
        vin.branch = br.branch;
        vin.proposal = ProposalId{first_proposal + br.branch.get() - 1};
        vin.proposal_generation = ProposalGeneration{cycle_id.get()};
        vin.candidate = *br.pr.candidate;
        vin.candidate_identity.tokenizer = draft_model.tokenizer.id;
        vin.candidate_identity.vocab_size = draft_model.tokenizer.vocab_size;
        vin.proposer = draft_model;
        vin.verifier = target_model;
        vin.compatibility.proposer = draft_model;
        vin.compatibility.verifier = target_model;
        vin.compatibility.protocol_version = 1;
        vin.authoritative_state = base_state;
        vin.authoritative_generation = cycle_base;
        vin.authoritative_state_generation = base_state_gen;
        vin.dispatch = plan.dispatch;
        vin.epoch = cycle_epoch;
        auto vr = verifier->verify(vin);
        if (vr.is_error()) {
            return Result<CycleOutcome>::err(vr.error_code(), vr.error().message);
        }
        if (limits.tenant_max_speculative_budget_ns != 0) {
            std::lock_guard<std::mutex> g(impl_->mtx);
            impl_->tenants[flight.tenant].work_ns += vr.value().execution_measured_ns;
        }
        accepted.push_back(vr.value());
    }

    std::lock_guard<std::mutex> g(impl_->mtx);
    auto it = impl_->requests.find(id);
    if (it == impl_->requests.end()) {
        return Result<CycleOutcome>::err(ErrorCode::not_found, "unknown request");
    }
    auto& rs = it->second;

    // The completion is only valid under the authority the cycle started with:
    // a request that became terminal or cancelled, a newer attempt, or an
    // authoritative base that advanced while the work was in flight makes it
    // stale, and stale work commits nothing.
    const auto authority =
        impl_->check_authority(rs, cycle_epoch, cycle_attempt, cycle_base, 0);
    if (authority.is_error()) {
        auto o = CycleOutcome::make(CycleOutcomeKind::StaleAuthorityRejected);
        o.error = authority.error_code();
        o.summary = "authority changed while speculative work was in flight";
        ++impl_->stats.proposals_rejected_stale;
        impl_->push_event(id, "cycle.stale", o.summary, "{}");
        return Result<CycleOutcome>::ok(o);
    }

    // An acceptance can never cover more positions than its candidate holds.
    for (std::size_t i = 0; i < accepted.size(); ++i) {
        if (!accepted[i].is_failure() &&
            accepted[i].accepted_prefix > proposed[i].pr.candidate->size()) {
            auto o = CycleOutcome::make(CycleOutcomeKind::VerificationNonRetryableFailure);
            o.error = ErrorCode::acceptance_exceeds_candidate;
            o.summary = "verifier accepted more positions than the candidate holds";
            o.depth = depth;
            impl_->push_event(id, "cycle.verification_failed", o.summary, "{}");
            return Result<CycleOutcome>::ok(o);
        }
    }

    // A verifier failure is not an acceptance result: a failed branch can
    // neither win nor be reported as an accept or a reject.
    std::size_t winner = accepted.size();
    for (std::size_t i = 0; i < accepted.size(); ++i) {
        if (accepted[i].is_failure()) continue;
        if (winner == accepted.size()) {
            winner = i;
        } else if (accepted[i].accepted_prefix > accepted[winner].accepted_prefix) {
            winner = i;
        } else if (accepted[i].accepted_prefix == accepted[winner].accepted_prefix &&
                   proposed[i].branch.get() < proposed[winner].branch.get()) {
            winner = i;
        }
    }
    if (winner == accepted.size()) {
        auto o = CycleOutcome::make(accepted.front().retryable
                                        ? CycleOutcomeKind::VerificationRetryableFailure
                                        : CycleOutcomeKind::VerificationNonRetryableFailure);
        o.acceptance = AcceptanceOutcome::VerifierFailure;
        o.error = accepted.front().retryable ? ErrorCode::verification_retryable_failure
                                             : ErrorCode::verification_non_retryable_failure;
        o.summary = accepted.front().verifier_note;
        o.depth = depth;
        impl_->push_event(id, "cycle.verification_failed", o.summary, "{}");
        return Result<CycleOutcome>::ok(o);
    }

    const BranchId win_branch = proposed[winner].branch;
    const AcceptanceResult& win_accept = accepted[winner];
    const ProposalResult& win_pr = proposed[winner].pr;
    const std::uint32_t candidate_len = static_cast<std::uint32_t>(win_pr.candidate->size());
    const std::uint32_t accepted_prefix = win_accept.accepted_prefix;
    const std::uint32_t rejected_tokens = candidate_len - accepted_prefix;

    Proposal prop;
    prop.id = ProposalId{first_proposal + win_branch.get() - 1};
    prop.generation = ProposalGeneration{cycle_id.get()};
    prop.provenance = proposed[winner].provenance;
    prop.candidate = *win_pr.candidate;
    prop.token_identity.tokenizer = rs.req.draft_model.tokenizer.id;
    prop.token_identity.vocab_size = rs.req.draft_model.tokenizer.vocab_size;
    prop.base_state = rs.auth_state;
    prop.base_state_generation = rs.auth_state_gen;
    prop.speculative_state = win_pr.speculative_state.value_or(StateDescriptor{}).ref;
    prop.compute_spent = win_pr.compute_spent;
    prop.memory_held = win_pr.memory_held;
    prop.finalized = true;
    prop.eligible_for_verification = true;
    prop.committed = accepted_prefix > 0;

    CycleOutcome outcome;
    outcome.proposal = prop.id;
    outcome.branch = win_branch;
    outcome.depth = depth;
    outcome.proposed_tokens = candidate_len;

    // ProposalStarted / VerificationStarted are declared steps of the cycle:
    // without them every later transition (including Commit and Rollback) is
    // undeclared and the cycle never reaches its real final phase.
    // The steps are those of this cycle: another cycle of the request may be in
    // flight as well.
    SpeculativeStateMachine cycle(SpeculativePhase::ProposalDispatched);
    (void)cycle.apply(SpeculationEvent::ProposalStarted);
    (void)cycle.apply(SpeculationEvent::ProposalFinished);
    (void)cycle.apply(SpeculationEvent::PlanVerification);
    (void)cycle.apply(SpeculationEvent::ReserveVerification);
    (void)cycle.apply(SpeculationEvent::DispatchVerification);
    (void)cycle.apply(SpeculationEvent::VerificationStarted);
    (void)cycle.apply(SpeculationEvent::VerificationFinished);

    auto record_proposal = [&] {
        rs.proposals.push_back(prop);
        if (rs.proposals.size() > kMaxProposalHistory) {
            rs.proposals.erase(rs.proposals.begin(),
                               rs.proposals.begin() + kMaxProposalHistory / 2);
        }
    };

    auto retire_others = [&](std::size_t keep_index) {
        RollbackResult rb;
        rb.accepted_prefix = accepted_prefix;
        rb.rejected_tokens = rejected_tokens;
        rb.restored_generation = rs.auth_gen;
        rb.restored_state = rs.auth_state;
        rb.restored_state_generation = rs.auth_state_gen;
        rb.success = true;
        const std::uint64_t keep_branch = proposed[keep_index].branch.get();
        std::uint64_t loser_count = 0;
        // Record every branch that was proposed; the winner stays active, all
        // others are retired. Each branch has independent identity. Branch ids
        // are reused by every cycle, so the record always describes this
        // cycle's branch (its lineage and whether it won), and every losing
        // branch is counted exactly once.
        for (const auto& br : proposed) {
            const bool loser = (br.branch.get() != keep_branch);
            Branch nb;
            nb.id = br.branch;
            nb.request = rs.req.id;
            nb.sequence = rs.req.sequence;
            nb.attempt = rs.attempt;
            nb.cycle = cycle_id;
            nb.base_generation = cycle_base;
            nb.proposer = rs.req.draft_model;
            nb.retired = loser;
            bool found = false;
            for (auto& bb : rs.branches) {
                if (bb.id == br.branch) { bb = nb; found = true; break; }
            }
            if (!found) rs.branches.push_back(nb);
            if (loser) ++loser_count;
        }
        rb.retired_branches = static_cast<std::uint32_t>(loser_count);
        if (flight.release(rs)) ++rb.released_reservations;
        return rb;
    };

    if (accepted_prefix == candidate_len) {
        for (std::uint32_t i = 0; i < accepted_prefix; ++i) {
            rs.committed.push_back(win_pr.candidate->tokens[i].id);
        }
        rs.auth_gen = AuthGeneration{rs.auth_gen.get() + accepted_prefix};
        rs.auth_state.generation = StateGeneration{rs.auth_state.generation.get() + accepted_prefix};
        rs.auth_state_gen = rs.auth_state.generation;
        record_proposal();
        (void)cycle.apply(SpeculationEvent::AcceptFull);
        auto r2 = cycle.apply(SpeculationEvent::Commit);
        if (r2.has_value()) outcome.phase = r2.value();
        outcome.rollback = retire_others(winner);
        outcome.outcome = CycleOutcomeKind::VerificationSuccessFullAccept;
        outcome.acceptance = AcceptanceOutcome::FullAccept;
        outcome.commit.success = true;
        outcome.commit.committed_tokens = accepted_prefix;
        outcome.commit.accepted_prefix = accepted_prefix;
        outcome.commit.rejected_tokens = 0;
        outcome.commit.new_generation = rs.auth_gen;
        outcome.commit.new_state = rs.auth_state;
        outcome.commit.new_state_generation = rs.auth_state_gen;
        outcome.accepted_tokens = accepted_prefix;
        outcome.rejected_tokens = 0;
        ++impl_->stats.full_accept_count;
    } else if (accepted_prefix > 0) {
        for (std::uint32_t i = 0; i < accepted_prefix; ++i) {
            rs.committed.push_back(win_pr.candidate->tokens[i].id);
        }
        rs.auth_gen = AuthGeneration{rs.auth_gen.get() + accepted_prefix};
        rs.auth_state.generation = StateGeneration{rs.auth_state.generation.get() + accepted_prefix};
        rs.auth_state_gen = rs.auth_state.generation;
        record_proposal();
        (void)cycle.apply(SpeculationEvent::AcceptPartial);
        auto r2 = cycle.apply(SpeculationEvent::Commit);
        if (r2.has_value()) outcome.phase = r2.value();
        outcome.rollback = retire_others(winner);
        outcome.commit.success = true;
        outcome.commit.committed_tokens = accepted_prefix;
        outcome.commit.accepted_prefix = accepted_prefix;
        outcome.commit.rejected_tokens = rejected_tokens;
        outcome.commit.new_generation = rs.auth_gen;
        outcome.commit.new_state = rs.auth_state;
        outcome.commit.new_state_generation = rs.auth_state_gen;
        outcome.outcome = CycleOutcomeKind::VerificationSuccessPartialAccept;
        outcome.acceptance = AcceptanceOutcome::PartialAccept;
        outcome.accepted_tokens = accepted_prefix;
        outcome.rejected_tokens = rejected_tokens;
        ++impl_->stats.partial_accept_count;
        ++impl_->stats.rollback_count;
    } else {
        record_proposal();
        (void)cycle.apply(SpeculationEvent::RejectAll);
        auto r2 = cycle.apply(SpeculationEvent::Rollback);
        if (r2.has_value()) outcome.phase = r2.value();
        outcome.rollback = retire_others(winner);
        outcome.outcome = CycleOutcomeKind::VerificationRejectAll;
        outcome.accepted_tokens = 0;
        outcome.rejected_tokens = candidate_len;
        ++impl_->stats.full_reject_count;
        ++impl_->stats.rollback_count;
    }

    impl_->stats.tokens_proposed += candidate_len;
    impl_->stats.tokens_accepted += accepted_prefix;
    impl_->stats.tokens_rejected += rejected_tokens;
    ++impl_->stats.speculative_cycles_started;
    ++impl_->stats.proposals_produced;
    ++impl_->stats.verifications_run;
    impl_->scheduler->adaptive().record(
        candidate_len == 0 ? 0.0
                           : static_cast<double>(accepted_prefix) /
                                 static_cast<double>(candidate_len));

    impl_->push_event(id, "cycle.completed",
                      outcome.outcome == CycleOutcomeKind::VerificationSuccessFullAccept
                          ? "full accept"
                          : outcome.outcome == CycleOutcomeKind::VerificationSuccessPartialAccept
                                ? "partial accept"
                                : "reject all",
                      "{}");

    return Result<CycleOutcome>::ok(outcome);
}

}  // namespace speculation_fabric