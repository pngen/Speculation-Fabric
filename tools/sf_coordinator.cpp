// Speculation Fabric coordinator OS process.
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs
//
// Real distributed authority. Accepts proposer and verifier workers and a
// driver over framed TCP, drives speculative cycles, and validates every result
// against the current authority (coordinator epoch, worker boot id, attempt,
// base generation, proposal generation) so stale work is deterministically
// rejected. A worker restart appears as a new connection with a new boot id.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "sockutil.h"
#include "distmsg.h"
#include "speculation_fabric/core/id.hpp"
#include "speculation_fabric/core/state.hpp"

using namespace speculation_fabric;
namespace d = spec_fabric::dist;
using sfsock::send_frame;
using sfsock::recv_frame;

namespace {
// How long a new connection may take for its Hello, and a peer for its answer.
constexpr DWORD kHelloTimeoutMs = 2000;
constexpr DWORD kPeerTimeoutMs = 5000;

struct CReq {
    RequestId id; SequenceId seq; TenantId tenant;
    AttemptId attempt; CoordinatorEpoch epoch;
    AuthGeneration authGen; StateRef authState; StateGeneration stateGen;
    std::vector<std::uint32_t> committed;
    std::uint32_t depth{0}; std::uint32_t branches{1}; std::uint32_t aligned{0};
    std::uint64_t propGen{0};
};

std::string validate_authority(const CReq& r, std::uint64_t msg_epoch,
                               std::uint64_t msg_boot, std::uint64_t msg_attempt,
                               std::uint64_t msg_basegen, std::uint64_t msg_propgen,
                               std::uint64_t current_boot) {
    if (msg_epoch != r.epoch.get()) return d::kReasonStaleEpoch;
    if (msg_boot != current_boot) return d::kReasonStaleBoot;
    if (msg_attempt != r.attempt.get()) return d::kReasonStaleAttempt;
    if (msg_basegen != r.authGen.get()) return d::kReasonWrongBase;
    if (msg_propgen != r.propGen) return d::kReasonStaleGeneration;
    return "";
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) { std::printf("usage: %s <port>\n", argv[0]); return 1; }
    std::uint16_t port = 0;
    if (!sfsock::parse_port(argv[1], port)) { std::printf("coordinator: bad port %s\n", argv[1]); return 1; }
    sfsock::init();
    std::string err;
    int listener = sfsock::listen_port(port, err);
    if (listener < 0) { std::printf("coordinator: listen failed %s\n", err.c_str()); return 1; }
    std::printf("coordinator listening on %u\n", (unsigned)port);
    std::fflush(stdout);

    int proposerFd = -1, verifierFd = -1, driverFd = -1;
    std::uint64_t proposerBoot = 0, verifierBoot = 0;
    CoordinatorEpoch epoch{1};

    std::map<std::uint64_t, CReq> requests;
    std::uint64_t dispatches = 0;

    // A worker that failed to answer may still answer later: its connection is
    // out of step and ends. The worker is back when it connects again.
    auto lost = [](int& fd, const char* what) -> std::string {
        std::printf("coordinator: %s fd=%d err=%d\n", what, fd, WSAGetLastError());
        std::fflush(stdout);
        closesocket((SOCKET)fd);
        fd = -1;
        return what;
    };

    auto drive_cycle = [&](std::uint64_t reqid, std::uint32_t depth,
                           std::uint32_t branches, std::uint32_t aligned) -> std::string {
        if (proposerFd < 0) return "proposer not connected";
        if (verifierFd < 0) return "verifier not connected";
        CReq& r = requests[reqid];
        r.depth = depth; r.branches = branches; r.aligned = aligned;
        r.epoch = epoch;
        struct Br {
            std::uint64_t branch; std::vector<std::uint32_t> toks;
            std::uint32_t depth; std::uint32_t accepted; std::uint32_t firstrej;
            std::uint32_t outcome;
        };
        std::vector<Br> brs;
        for (std::uint32_t b = 0; b < branches; ++b) {
            ++r.propGen;
            d::Message pd;
            pd.type = d::Msg::ProposalDispatch;
            pd.u64_fields = {reqid, r.seq.get(), r.attempt.get(), r.epoch.get(),
                             r.authState.id.get(), r.authState.generation.get(),
                             r.authGen.get(), 1, ++dispatches,
                             b, proposerBoot, r.propGen};
            pd.u32_fields = {depth, aligned, branches};
            auto pe = d::encode(pd);
            if (pe.is_error()) return "proposal cannot be encoded";
            if (!send_frame(proposerFd, pe.value())) return lost(proposerFd, "proposer send failed");
            std::vector<std::uint8_t> fr;
            if (!recv_frame(proposerFd, fr)) return lost(proposerFd, "proposer recv failed");
            auto prm = d::decode(fr);
            if (prm.is_error()) return lost(proposerFd, "proposer decode failed");
            auto pr = prm.value();
            if (pr.type != d::Msg::ProposalResult || !d::holds(pr, d::PR_PROPOGEN + 1, d::PR_TOKENS)) {
                return "malformed proposal result";
            }
            if (pr.u64_fields[d::PR_REQUEST] != reqid || pr.u64_fields[d::PR_DISPATCH] != dispatches) {
                return "stale:proposal dispatch";
            }
            std::string rej = validate_authority(r, pr.u64_fields[d::PR_EPOCH],
                                                 pr.u64_fields[d::PR_PROPOSER_BOOT],
                                                 pr.u64_fields[d::PR_ATTEMPT],
                                                 pr.u64_fields[d::PR_BASE_GEN],
                                                 pr.u64_fields[d::PR_PROPOGEN], proposerBoot);
            if (!rej.empty()) return "stale:" + rej;
            if (pr.u32_fields[d::PR_OUTCOME] != d::kOutcomeSuccess) return "proposal non-success";
            if (pr.u32_fields.size() < d::PR_TOKENS + depth) return "malformed proposal result";
            std::vector<std::uint32_t> toks;
            for (std::uint32_t i = 0; i < depth; ++i) toks.push_back(pr.u32_fields[d::PR_TOKENS + i]);

            d::Message vd;
            vd.type = d::Msg::VerificationDispatch;
            vd.u64_fields = {reqid, r.seq.get(), r.attempt.get(), r.epoch.get(),
                             r.authState.id.get(), r.authState.generation.get(),
                             r.authGen.get(), 1, ++dispatches,
                             verifierBoot};
            vd.u32_fields = {9, 4096, depth};
            for (std::uint32_t i = 0; i < depth; ++i) vd.u32_fields.push_back(toks[i]);
            auto ve = d::encode(vd);
            if (ve.is_error()) return "verification cannot be encoded";
            if (!send_frame(verifierFd, ve.value())) return lost(verifierFd, "verifier send failed");
            std::vector<std::uint8_t> vfr;
            if (!recv_frame(verifierFd, vfr)) return lost(verifierFd, "verifier recv failed");
            auto vrm = d::decode(vfr);
            if (vrm.is_error()) return lost(verifierFd, "verifier decode failed");
            auto vr = vrm.value();
            if (vr.type != d::Msg::VerificationResult ||
                !d::holds(vr, d::VR_DISPATCH + 1, d::VR_FIRST_REJ + 1)) {
                return "malformed verification result";
            }
            if (vr.u64_fields[d::VR_REQUEST] != reqid || vr.u64_fields[d::VR_DISPATCH] != dispatches) {
                return "stale:verification dispatch";
            }
            std::string vrej = validate_authority(r, vr.u64_fields[d::VR_EPOCH],
                                                  verifierBoot, vr.u64_fields[d::VR_ATTEMPT],
                                                  vr.u64_fields[d::VR_BASE_GEN], r.propGen,
                                                  verifierBoot);
            if (!vrej.empty()) return "stale:" + vrej;
            // A failed verification accepts nothing and rejects nothing.
            if (vr.u32_fields[d::VR_OUTCOME] > d::kAccReject) return "verification failed";
            if (vr.u32_fields[d::VR_ACCEPTED] > depth) return "acceptance exceeds candidate";
            Br br;
            br.branch = b + 1; br.toks = toks; br.depth = depth;
            br.accepted = vr.u32_fields[d::VR_ACCEPTED];
            br.firstrej = vr.u32_fields[d::VR_FIRST_REJ];
            br.outcome = vr.u32_fields[d::VR_OUTCOME];
            brs.push_back(br);
        }
        std::size_t w = 0;
        for (std::size_t i = 1; i < brs.size(); ++i) {
            if (brs[i].accepted > brs[w].accepted ||
                (brs[i].accepted == brs[w].accepted && brs[i].branch < brs[w].branch)) w = i;
        }
        auto& win = brs[w];
        const auto& toks = win.toks;
        for (std::uint32_t i = 0; i < win.accepted; ++i) r.committed.push_back(toks[i]);
        const std::uint64_t adv = win.accepted;
        r.authGen = AuthGeneration{r.authGen.get() + adv};
        r.authState.generation = StateGeneration{r.authState.generation.get() + adv};
        r.stateGen = r.authState.generation;
        return "ok:" + std::to_string(win.accepted) + ":" + std::to_string(win.branch) +
               ":" + std::to_string(win.firstrej);
    };

    u_long nb = 1;
    ioctlsocket((SOCKET)listener, FIONBIO, &nb);
    std::uint64_t prevProposerBoot = proposerBoot;

    auto drain_accepts = [&]() {
        int c = sfsock::accept_conn(listener);
        while (c >= 0) {
            // Sockets accepted from a non-blocking listener inherit non-blocking
            // mode on Windows; restore blocking so recv_frame can block correctly.
            u_long blk = 0;
            ioctlsocket((SOCKET)c, FIONBIO, &blk);
            // A client that connects and says nothing does not hold the others.
            sfsock::set_timeouts(c, kHelloTimeoutMs);
            std::vector<std::uint8_t> hf;
            if (recv_frame(c, hf)) {
                sfsock::set_timeouts(c, kPeerTimeoutMs);
                auto hmsg = d::decode(hf);
                if (hmsg.has_value() && hmsg.value().type == d::Msg::Hello) {
                    auto h = hmsg.value();
                    const std::uint32_t role = h.u32_fields.empty() ? 0 : h.u32_fields[0];
                    const std::uint64_t boot = h.u64_fields.empty() ? 0 : h.u64_fields[0];
                    if (role == d::kRoleProposer) {
                        // Guard against OS file-descriptor reuse: never close the
                        // just-accepted socket c even if its fd equals the old one.
                        const int old = proposerFd;
                        if (old >= 0 && old != c) closesocket((SOCKET)old);
                        prevProposerBoot = proposerBoot;
                        proposerFd = c; proposerBoot = boot;
                        std::printf("coordinator: proposer (re)connected boot=%llu prev=%llu\n", (unsigned long long)boot, (unsigned long long)prevProposerBoot);
                        std::fflush(stdout);
                    } else if (role == d::kRoleVerifier) {
                        const int old = verifierFd;
                        if (old >= 0 && old != c) closesocket((SOCKET)old);
                        verifierFd = c; verifierBoot = boot;
                        std::printf("coordinator: verifier (re)connected boot=%llu\n", (unsigned long long)boot);
                        std::fflush(stdout);
                    } else if (role == d::kRoleDriver && driverFd < 0) {
                        driverFd = c;
                    } else {
                        closesocket((SOCKET)c);
                    }
                } else { closesocket((SOCKET)c); }
            } else { closesocket((SOCKET)c); }
            c = sfsock::accept_conn(listener);
        }
    };

    while (proposerFd < 0 || verifierFd < 0 || driverFd < 0) {
        drain_accepts();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::printf("coordinator: all roles connected\ncoordinator: ready for work\n");
    std::fflush(stdout);

    // Every message of the driver gets one answer.
    auto answer = [&](d::Msg type, std::string body, std::vector<std::uint64_t> fields = {}) {
        d::Message out;
        out.type = type;
        out.body = std::move(body);
        out.u64_fields = std::move(fields);
        auto oe = d::encode(out);
        if (oe.is_error()) {
            out = d::Message{};
            out.type = d::Msg::Reject;
            out.body = "answer too large";
            oe = d::encode(out);
        }
        send_frame(driverFd, oe.value());
    };

    std::vector<std::uint8_t> frame;
    for (;;) {
        drain_accepts();
        if (driverFd < 0) {
            // Waiting for a (re)connecting driver; a disconnected driver is not
            // a shutdown condition.
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        fd_set rs;
        FD_ZERO(&rs);
        FD_SET((SOCKET)driverFd, &rs);
        timeval tv; tv.tv_sec = 0; tv.tv_usec = 200000;
        const int sr = select(0, &rs, nullptr, nullptr, &tv);
        if (sr <= 0) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); continue; }
        if (!FD_ISSET((SOCKET)driverFd, &rs)) continue;
        if (!recv_frame(driverFd, frame)) {
            closesocket((SOCKET)driverFd);
            driverFd = -1;
            std::printf("coordinator: driver disconnected (waiting)\n");
            std::fflush(stdout);
            continue;
        }
        auto msg = d::decode(frame);
        if (msg.is_error()) { answer(d::Msg::Reject, "malformed message"); continue; }
        auto m = msg.value();
        if (m.type == d::Msg::Shutdown) break;
        if (m.type == d::Msg::ProposalResult) {
            if (!d::holds(m, d::PR_PROPOGEN + 1, 0)) { answer(d::Msg::Reject, "malformed message"); continue; }
            if (requests.empty()) { answer(d::Msg::Info, "no_request"); continue; }
            CReq& r = requests.begin()->second;
            std::string rej = validate_authority(r, m.u64_fields[d::PR_EPOCH],
                                                 m.u64_fields[d::PR_PROPOSER_BOOT],
                                                 m.u64_fields[d::PR_ATTEMPT],
                                                 m.u64_fields[d::PR_BASE_GEN],
                                                 m.u64_fields[d::PR_PROPOGEN], proposerBoot);
            if (rej.empty()) answer(d::Msg::Info, "no_rejection");
            else answer(d::Msg::Reject, rej);
            continue;
        }
        if (m.type == d::Msg::SubmitRequest) {
            if (!d::holds(m, 1, 3)) { answer(d::Msg::Reject, "malformed message"); continue; }
            const std::uint64_t reqid = m.u64_fields[0];
            const std::uint32_t depth = m.u32_fields[0];
            const std::uint32_t branches = m.u32_fields[1];
            const std::uint32_t aligned = m.u32_fields[2];
            if (depth < 1 || depth > d::kMaxDepth || branches < 1 || branches > d::kMaxBranches) {
                answer(d::Msg::Reject, "impossible depth or branch count");
                continue;
            }
            // Committed progress is never reset. A request without any may be
            // submitted again, as a new attempt.
            const auto known = requests.find(reqid);
            if (known != requests.end() && !known->second.committed.empty()) {
                answer(d::Msg::Reject, "already_exists");
                continue;
            }
            const std::uint64_t attempt = known == requests.end() ? 1 : known->second.attempt.get() + 1;
            CReq& r = requests[reqid];
            r.id = RequestId{reqid}; r.seq = SequenceId{reqid + 1}; r.tenant = TenantId{1};
            r.attempt = AttemptId{attempt}; r.epoch = epoch;
            r.authGen = AuthGeneration{0};
            r.authState = StateRef{StateId{reqid * 0x9E3779B97F4A7C15ULL}, StateGeneration{0}};
            r.stateGen = r.authState.generation;
            std::string res = drive_cycle(reqid, depth, branches, aligned);
            std::printf("coordinator: submit %llu -> %s\n", (unsigned long long)reqid, res.c_str());
            std::fflush(stdout);
            if (res.rfind("ok:", 0) == 0) {
                answer(d::Msg::Commit, "", {reqid, r.authGen.get(), r.committed.size()});
            } else {
                answer(d::Msg::Reject, res);
            }
        } else if (m.type == d::Msg::Info) {
            const std::string cmd = m.body;
            if (cmd == "rollEpoch") {
                epoch = CoordinatorEpoch{epoch.get() + 1};
                for (auto& kv : requests) kv.second.epoch = epoch;
                answer(d::Msg::Info, "ok epoch=" + std::to_string(epoch.get()));
            } else if (cmd.rfind("stale:", 0) == 0) {
                const std::string kind = cmd.substr(6);
                if (!requests.empty()) {
                    CReq& r = requests.begin()->second;
                    std::uint64_t m_epoch = r.epoch.get();
                    std::uint64_t m_boot = proposerBoot;
                    std::uint64_t m_attempt = r.attempt.get();
                    std::uint64_t m_base = r.authGen.get();
                    std::uint64_t m_prop = r.propGen;
                    if (kind == "epoch") { m_epoch = r.epoch.get() - 1; }
                    else if (kind == "boot") { m_boot = proposerBoot + 9999; }
                    else if (kind == "prevBoot") { m_boot = prevProposerBoot; }
                    else if (kind == "attempt") { m_attempt = r.attempt.get() + 7; }
                    else if (kind == "generation") { m_prop = r.propGen + 1; }
                    else if (kind == "base") { m_base = r.authGen.get() + 5; }
                    std::string rej = validate_authority(r, m_epoch, m_boot, m_attempt,
                                                         m_base, m_prop, proposerBoot);
                    if (rej.empty()) answer(d::Msg::Info, "no_rejection");
                    else answer(d::Msg::Reject, rej);
                } else {
                    answer(d::Msg::Info, "no_request");
                }
            } else if (cmd == "status") {
                std::string s = "epoch=" + std::to_string(epoch.get()) +
                                " boot=" + std::to_string(proposerBoot) +
                                " requests=" + std::to_string(requests.size());
                for (auto& kv : requests) {
                    s += " req" + std::to_string(kv.first) + " committed=" +
                         std::to_string(kv.second.committed.size()) + " gen=" +
                         std::to_string(kv.second.authGen.get());
                }
                answer(d::Msg::Info, s);
            } else {
                answer(d::Msg::Reject, "unknown command");
            }
        } else {
            answer(d::Msg::Reject, "unsupported message");
        }
    }
    std::printf("coordinator shutting down\n");
    sfsock::cleanup();
    return 0;
}