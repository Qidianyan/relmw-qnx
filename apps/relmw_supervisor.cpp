// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 elidot
// relmw_supervisor: the reliability middleware as a real-time supervisor process.
//
//  * Control loop thread: SCHED_FIFO (or SCHED_SPORADIC on QNX) priority, paced by a periodic kernel timer
//    (QNX: timer_create -> pulse -> MsgReceivePulse). Every robot tick waits for the timer; lateness of every
//    release is recorded in a histogram (p50/p99/max, deadline misses).
//  * Control surface: QNX resource manager /dev/relmw/{status,events,ctl} (Linux host: files + FIFO in /tmp/relmw).
//  * Logging: slog2 on QNX (`slog2info -b relmw`), stderr on Linux.
//  * Watchdog: optional HAM self-attach with heartbeat (--ham), plus apps/relmw_ham_setup for restart-on-death.
//  * Telemetry: pre-allocated 128-byte TelemetryRing + optional non-blocking UDP stream (--telemetry-udp HOST:PORT).
//  * Robot source: the in-process PushSim2D (default, bit-identical to the benchmark) or the driver process
//    relmw_robotd over the fixed-size robot link (--robot PATH): one request -> one reply, synchronous, like
//    QNX MsgSend/MsgReceive/MsgReply. If the link drops mid-episode the episode is re-run from the same seed
//    after reconnecting (process-level recovery; the task-level rollback/retry layer is untouched).
//
//   relmw_supervisor [--episodes N] [--period-us 2000] [--arm mw|naive|none] [--nominal] [--prio 40]
//                    [--sched fifo|sporadic|other] [--mount DIR] [--library FILE] [--report FILE] [--ham]
//                    [--heartbeat-ms N] [--robot PATH] [--cpu N | --cluster NAME] [--plan push_A,push_B]
//                    [--shield] [--policy scripted|mlp|mlp_q12] [--preset standard|medical_vial]
//                    [--telemetry-udp HOST:PORT] [--telemetry-bin FILE]
#include "relmw/experiment.hpp"
#include "relmw/latency.hpp"
#include "relmw/nn_policy.hpp"
#include "relmw/platform.hpp"
#include "relmw/policy.hpp"
#include "relmw/robot_link.hpp"
#include "relmw/robot_link_os.hpp"
#include "relmw/safety_shield.hpp"
#include "relmw/telemetry_bridge.hpp"
#include "relmw/verifier.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <fstream>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace relmw;
namespace pf = relmw::platform;

namespace {

struct Shared {
  std::mutex mu;
  // counters
  int episodes = 0, success = 0, recovered = 0, escalated = 0, failures_detected = 0;
  int robot_link_errors = 0;
  int cur_ep = 0; std::string cur_fault = "-", cur_subtask = "-", cur_strategy = "-"; int cur_attempt = 0;
  std::deque<std::string> events;     // ring buffer, newest last
  LatencyStats lat, compute;
  long ticks = 0;
  // commands
  std::string arm = "mw";
  std::string robot_desc = "in-process";    // "in-process" or the --robot PATH
  int force_fault = -2;               // -2 = random field faults, -1 = nominal, >=0 forced
  bool paused = false, knock = false;
  std::string cluster = "-";          // CPU cluster of the CONTROL thread; "-" = default affinity
  std::string affinity = "?";         // thread_affinity_text() sampled ON the control thread (status is served by
                                      // the control-surface thread, whose own affinity is not the one we report)
  std::string plan;                   // planned subtask order (CSV); empty = built-in order (default)
  std::vector<Subtask> task_proto;    // pristine built-in task; its names validate a plan (dry apply_plan)
  bool shield_on = false;             // 1 kHz Simplex SafetyShield active on control thread
  std::uint64_t shield_interventions = 0;
  std::uint64_t zone_intrusions = 0;
  PolicyKind policy_kind = PolicyKind::Scripted;
  CellPreset preset = CellPreset::Standard;
  std::atomic<bool> quit{false};
  std::atomic<size_t> lib_entries{0};   // read by the resmgr thread; the map itself is only touched by the control thread
};

Shared S;
volatile std::sig_atomic_t g_sig_quit = 0;

extern "C" void on_signal(int) {
  g_sig_quit = 1;
}

inline bool should_quit() noexcept {
  return g_sig_quit != 0 || S.quit.load(std::memory_order_relaxed);
}

std::uint8_t arm_id_of(const std::string& arm) noexcept {
  if (arm == "none") return 0u;
  if (arm == "naive") return 1u;
  return 2u;
}

const char* platform_name() {
#if defined(RELMW_QNX_SIM)
  return "QNX API simulation on Linux (not QNX)";
#elif defined(__QNX__)
  return "QNX";
#else
  return "POSIX host";
#endif
}

void push_event(const std::string& line) {
  S.events.push_back(line);
  while (S.events.size() > 64) S.events.pop_front();
}

std::string us(std::int64_t ns) { char b[32]; std::snprintf(b, sizeof b, "%.1f", ns / 1000.0); return b; }

// Watchdog heartbeat by TIME, not by tick count: beat at least every heartbeat_period/2 so that even a paused
// supervisor (main()'s paused-wait loop) keeps the watchdog alive. heartbeat_period defaults to the named
// constant kHeartbeatPeriodMs (100 ms) and is overridden by --heartbeat-ms.
constexpr std::int64_t kHeartbeatPeriodMs = 100;
std::int64_t heartbeat_period_ns = kHeartbeatPeriodMs * 1000000LL;
std::int64_t last_hb_ns = 0;

void heartbeat_if_due() {
  const std::int64_t now = pf::now_ns();
  if (now - last_hb_ns >= heartbeat_period_ns / 2) {
    last_hb_ns = now;
    pf::watchdog_heartbeat();
  }
}

std::string status_text(std::int64_t period_ns, size_t lib_entries, const std::string& library_file) {
  std::lock_guard<std::mutex> g(S.mu);
  std::ostringstream o;
  o << "relmw supervisor on " << platform_name() << "\n"
    << "arm=" << S.arm << " paused=" << (S.paused ? "yes" : "no") << "\n"
    << "robot=" << S.robot_desc << "\n"
    << "plan=" << (S.plan.empty() ? "default" : S.plan) << "\n"
    << "episodes=" << S.episodes << " success=" << S.success << " recovered=" << S.recovered
    << " failures_detected=" << S.failures_detected << " escalated=" << S.escalated << "\n"
    << "robot_link_errors=" << S.robot_link_errors << "\n"
    << "current: ep=" << S.cur_ep << " fault=" << S.cur_fault << " subtask=" << S.cur_subtask
    << " attempt=" << S.cur_attempt << " strategy=" << S.cur_strategy << "\n"
    << "control loop: period_us=" << us(period_ns) << " ticks=" << S.ticks
    << " release_latency_us p50=" << us(S.lat.quantile(0.5)) << " p99=" << us(S.lat.quantile(0.99))
    << " max=" << us(S.lat.max()) << " deadline_misses=" << S.lat.deadline_misses() << "\n"
    << "compute_per_tick_us p50=" << us(S.compute.quantile(0.5)) << " p99=" << us(S.compute.quantile(0.99))
    << " max=" << us(S.compute.max()) << "\n"
    << "control_affinity=" << S.cluster << " " << S.affinity << "\n"
    << "safety_shield=" << (S.shield_on ? "on" : "off")
    << " shield_interventions=" << S.shield_interventions
    << " zone_intrusions=" << S.zone_intrusions
    << " policy=" << to_string(S.policy_kind) << "\n"
    << "failure_library_entries=" << lib_entries << "\n"
    << "failure_library_file=" << (library_file.empty() ? "-" : library_file) << "\n";
  return o.str();
}

std::string events_text() {
  std::lock_guard<std::mutex> g(S.mu);
  std::string s;
  for (auto& e : S.events) s += e + "\n";
  return s;
}

std::string handle_command(const std::string& line) {
  std::istringstream is(line);
  std::string cmd, arg;
  is >> cmd >> arg;
  std::lock_guard<std::mutex> g(S.mu);
  if (cmd == "fault") {
    if (arg == "none") S.force_fault = 0;
    else if (arg == "bump") S.force_fault = 1;
    else if (arg == "percep_bias") S.force_fault = 2;
    else if (arg == "slippery") S.force_fault = 3;
    else if (arg == "random") S.force_fault = -2;
    else if (arg == "nominal") S.force_fault = -1;
    else return "ERR fault none|bump|percep_bias|slippery|random|nominal";
    push_event("CTL fault " + arg + " (from next episode)");
    return "OK fault " + arg;
  }
  if (cmd == "arm") {
    if (arg != "mw" && arg != "naive" && arg != "none") return "ERR arm mw|naive|none";
    S.arm = arg; push_event("CTL arm " + arg + " (from next episode)");
    return "OK arm " + arg;
  }
  if (cmd == "plan") {
    if (arg == "default") { S.plan.clear(); push_event("CTL plan default (from next episode)"); return "OK plan default"; }
    std::vector<std::string> items;
    std::string e;
    if (!parse_plan(arg, items, &e)) return "ERR plan: " + e;
    std::vector<Subtask> dry = S.task_proto;         // dry run against make_task's names
    if (!apply_plan(dry, items, &e)) return "ERR plan: " + e;
    S.plan = arg;
    push_event("CTL plan " + arg + " (from next episode)");
    return "OK plan " + arg;
  }
  if (cmd == "shield") {
    if (arg == "on") S.shield_on = true;
    else if (arg == "off") S.shield_on = false;
    else return "ERR shield on|off";
    push_event("CTL shield " + arg + " (from next episode)");
    return "OK shield " + arg;
  }
  if (cmd == "policy") {
    if (arg == "scripted") S.policy_kind = PolicyKind::Scripted;
    else if (arg == "mlp" || arg == "tiny_mlp_fp32") S.policy_kind = PolicyKind::TinyMLP_FP32;
    else if (arg == "mlp_q12" || arg == "tiny_mlp_q12") S.policy_kind = PolicyKind::TinyMLP_Q12;
    else return "ERR policy scripted|mlp|mlp_q12";
    push_event("CTL policy " + arg + " (from next episode)");
    return "OK policy " + arg;
  }
  if (cmd == "knock") { S.knock = true; return "OK knock"; }
  if (cmd == "pause") { S.paused = true; return "OK pause"; }
  if (cmd == "resume") { S.paused = false; return "OK resume"; }
  if (cmd == "reset-stats") { S.lat.reset(); S.compute.reset(); return "OK reset-stats"; }
  if (cmd == "quit") { S.quit = true; return "OK quit"; }
  return "ERR commands: fault <x> | arm <mw|naive|none> | plan <csv> | shield <on|off> | policy <scripted|mlp|mlp_q12> | knock | pause | resume | reset-stats | quit";
}

// Real-time robot adapter: wraps any RobotAdapter (the in-process PushSim2D or a RemoteRobot over the
// driver process), paces every tick on the real-time timer, measures release latency + compute time,
// emits 128-byte CRC-32 TelemetryFrames into the pre-allocated ring / non-blocking UDP socket, and
// services the knock control command.
class RealtimeRobot : public RobotAdapter {
 public:
  explicit RealtimeRobot(pf::PeriodicTimer& t, TelemetryRing* ring = nullptr, int udp_fd = -1,
                         sockaddr_in udp_addr = {})
      : timer_(t), ring_(ring), udp_fd_(udp_fd), udp_addr_(udp_addr) {}
  void bind(RobotAdapter& dev, std::function<void()> knock_cb, std::function<long()> ticks_cb) {
    dev_ = &dev;
    knock_cb_ = std::move(knock_cb);
    ticks_cb_ = std::move(ticks_cb);
  }
  void set_telemetry_target(int ep, std::uint8_t arm_id, std::uint8_t pol_kind, bool shield_on,
                            SafetyShield* shield, ShieldedRobotAdapter* shield_adapter) noexcept {
    tel_ep_ = ep;
    tel_arm_id_ = arm_id;
    tel_pol_kind_ = pol_kind;
    tel_shield_on_ = shield_on;
    shield_ = shield;
    shield_adapter_ = shield_adapter;
    tel_subtask_id_ = 0;
    tel_attempt_ = 0;
    tel_strat_id_ = 0;
    tel_fail_mode_ = 0;
    tel_corr_ = false;
  }
  void clear_telemetry_targets() noexcept {
    shield_ = nullptr;
    shield_adapter_ = nullptr;
  }
  void set_telemetry_context(std::uint8_t subtask_id, std::uint8_t attempt, std::uint8_t strat_id,
                             std::uint8_t fail_mode, bool corr) noexcept {
    tel_subtask_id_ = subtask_id;
    tel_attempt_ = attempt;
    tel_strat_id_ = strat_id;
    tel_fail_mode_ = fail_mode;
    tel_corr_ = corr;
  }
  void emit_telemetry(const Obs& obs, Vec2 target, std::int64_t ts_ns, std::int64_t late_ns,
                      std::int64_t compute_ns, std::uint32_t reconnects, std::uint16_t extra_flags) noexcept {
    if (!ring_) return;
    TelemetryFrame f{};
    f.flags = static_cast<std::uint16_t>((tel_shield_on_ ? kTelShieldEnabled : kTelNone) | extra_flags);
    if (shield_adapter_ && tel_shield_on_ && shield_adapter_->last_decision().intervened()) {
      f.flags |= kTelShieldIntervened;
    }
    if (tel_corr_) f.flags |= kTelCorrelatedFail;
    f.episode = tel_ep_;
    f.timestamp_ns = ts_ns;
    f.release_latency_ns = late_ns;
    f.pusher_xy[0] = static_cast<float>(obs.pusher.x);
    f.pusher_xy[1] = static_cast<float>(obs.pusher.y);
    const Vec2 des = shield_adapter_ ? shield_adapter_->last_desired() : target;
    const Vec2 safe = shield_adapter_ ? shield_adapter_->last_decision().safe_target : target;
    f.desired_xy[0] = static_cast<float>(des.x);
    f.desired_xy[1] = static_cast<float>(des.y);
    f.safe_xy[0] = static_cast<float>(safe.x);
    f.safe_xy[1] = static_cast<float>(safe.y);
    f.obj_xy[0] = static_cast<float>(obs.obj[0].x);
    f.obj_xy[1] = static_cast<float>(obs.obj[0].y);
    f.obj_xy[2] = static_cast<float>(obs.obj[1].x);
    f.obj_xy[3] = static_cast<float>(obs.obj[1].y);
    const Vec2 g0 = goal_of(0), g1 = goal_of(1);
    f.goal_xy[0] = static_cast<float>(g0.x);
    f.goal_xy[1] = static_cast<float>(g0.y);
    f.goal_xy[2] = static_cast<float>(g1.x);
    f.goal_xy[3] = static_cast<float>(g1.y);
    f.min_clearance_m = shield_ ? static_cast<float>(shield_->signed_zone_clearance(obs.pusher, false)) : 1.0f;
    f.compute_us = static_cast<float>(compute_ns) / 1000.0f;
    f.shield_interventions = shield_ ? static_cast<std::uint32_t>(shield_->stats().interventions) : 0u;
    f.robot_reconnects = reconnects;
    f.shield_reason_mask = shield_adapter_ ? static_cast<std::uint16_t>(shield_adapter_->last_decision().reason_mask) : 0u;
    f.arm_id = tel_arm_id_;
    f.strategy_id = tel_strat_id_;
    f.failure_mode = tel_fail_mode_;
    f.subtask_id = tel_subtask_id_;
    f.attempt = tel_attempt_;
    f.policy_kind = tel_pol_kind_;
    f.tick = static_cast<std::uint64_t>(last_ticks_);
    ring_->emit(f);
    if (udp_fd_ >= 0) {
      (void)::sendto(udp_fd_, &f, sizeof f, 0, reinterpret_cast<const sockaddr*>(&udp_addr_), sizeof udp_addr_);
    }
  }
  Obs get_obs() override { return dev_->get_obs(); }
  Vec2 robot_pose() override { return dev_->robot_pose(); }
  void move_robot_to(Vec2 pose, int steps) override {
    for (int k = 0; k < steps; ++k) {
      if (should_quit()) break;
      step(pose);
      if ((dev_->robot_pose() - pose).norm() < 0.01) break;
    }
  }
  Obs step(Vec2 target) override {
    const std::int64_t now_before = pf::now_ns();
    const bool has_compute = (last_wake_ != 0);
    const std::int64_t compute_ns = has_compute && now_before > last_wake_ ? (now_before - last_wake_) : 0;
    std::int64_t late = timer_.wait_tick();
    last_wake_ = pf::now_ns();
    if (late < 0 || should_quit()) { S.quit = true; return dev_->get_obs(); }
    bool do_knock = false;
    std::uint32_t reconnects_now = 0;
    {
      std::lock_guard<std::mutex> g(S.mu);
      if (has_compute) S.compute.record(compute_ns);   // work done since the previous release, guarded by S.mu
      S.lat.record(late);
      ++S.ticks;
      if (S.knock) { S.knock = false; do_knock = true; }
      reconnects_now = static_cast<std::uint32_t>(S.robot_link_errors);
    }
    if (do_knock && knock_cb_) knock_cb_();
    if (ticks_cb_) last_ticks_ = ticks_cb_();          // event log line prints the robot's tick count
    heartbeat_if_due();
    const std::int64_t t_step0 = pf::now_ns();
    Obs o = dev_->step(target);
    const std::int64_t step_ns = std::max<std::int64_t>(0, pf::now_ns() - t_step0);
    emit_telemetry(o, target, last_wake_, late, has_compute ? compute_ns : step_ns, reconnects_now, 0u);
    return o;
  }
  long robot_ticks() const { return last_ticks_; }
 private:
  pf::PeriodicTimer& timer_;
  RobotAdapter* dev_ = nullptr;
  std::function<void()> knock_cb_;
  std::function<long()> ticks_cb_;
  std::int64_t last_wake_ = 0;
  long last_ticks_ = 0;
  TelemetryRing* ring_ = nullptr;
  int udp_fd_ = -1;
  sockaddr_in udp_addr_{};
  SafetyShield* shield_ = nullptr;
  ShieldedRobotAdapter* shield_adapter_ = nullptr;
  int tel_ep_ = 0;
  std::uint8_t tel_arm_id_ = 2;
  std::uint8_t tel_pol_kind_ = 0;
  bool tel_shield_on_ = false;
  std::uint8_t tel_subtask_id_ = 0;
  std::uint8_t tel_attempt_ = 0;
  std::uint8_t tel_strat_id_ = 0;
  std::uint8_t tel_fail_mode_ = 0;
  bool tel_corr_ = false;
};

}  // namespace

int main(int argc, char** argv) {
  int episodes = 20, prio = 40, heartbeat_ms = kHeartbeatPeriodMs;
  std::int64_t period_ns = 2000000;
  std::string sched = "fifo", report, library, robot_path, cluster, plan_flag;
  std::string telemetry_udp, telemetry_bin;
  bool ham = false;
#ifdef __QNX__
  std::string mount = "/dev/relmw";
#else
  std::string mount = "/tmp/relmw";
#endif
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> std::string { if (i + 1 >= argc) { std::fprintf(stderr, "missing value for %s\n", a.c_str()); std::exit(2); } return argv[++i]; };
    if (a == "--episodes") episodes = std::atoi(next().c_str());
    else if (a == "--period-us") period_ns = std::atoll(next().c_str()) * 1000;
    else if (a == "--arm") S.arm = next();
    else if (a == "--nominal") S.force_fault = -1;
    else if (a == "--prio") prio = std::atoi(next().c_str());
    else if (a == "--sched") sched = next();
    else if (a == "--mount") mount = next();
    else if (a == "--library") library = next();
    else if (a == "--report") report = next();
    else if (a == "--ham") ham = true;
    else if (a == "--heartbeat-ms") heartbeat_ms = std::atoi(next().c_str());
    else if (a == "--robot") robot_path = next();
    else if (a == "--cpu") cluster = "_cpu-" + next();   // validated strictly by set_thread_cluster
    else if (a == "--cluster") cluster = next();
    else if (a == "--plan") plan_flag = next();
    else if (a == "--shield") S.shield_on = true;
    else if (a == "--policy") {
      std::string p = next();
      if (p == "scripted") S.policy_kind = PolicyKind::Scripted;
      else if (p == "mlp" || p == "tiny_mlp_fp32") S.policy_kind = PolicyKind::TinyMLP_FP32;
      else if (p == "mlp_q12" || p == "tiny_mlp_q12") S.policy_kind = PolicyKind::TinyMLP_Q12;
      else { std::fprintf(stderr, "unknown --policy %s\n", p.c_str()); return 2; }
    } else if (a == "--preset") {
      std::string pr = next();
      if (pr == "standard") S.preset = CellPreset::Standard;
      else if (pr == "medical_vial") S.preset = CellPreset::MedicalVial;
      else { std::fprintf(stderr, "unknown --preset %s\n", pr.c_str()); return 2; }
    } else if (a == "--telemetry-udp" || a == "--udp") {
      telemetry_udp = next();
    } else if (a == "--telemetry-bin") {
      telemetry_bin = next();
    }
    else { std::fprintf(stderr, "see header of apps/relmw_supervisor.cpp for usage\n"); return 2; }
  }
  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);
  const bool robot_mode = !robot_path.empty();
  heartbeat_period_ns = heartbeat_ms * 1000000LL;
  pf::log_init("relmw");
  pf::log(pf::Level::Info, "relmw_supervisor start: platform=%s period_us=%lld sched=%s prio=%d episodes=%d robot=%s",
          platform_name(), (long long)(period_ns / 1000), sched.c_str(), prio, episodes,
          robot_mode ? robot_path.c_str() : "in-process");

  TelemetryRing telemetry_ring(4096);
  int udp_fd = -1;
  sockaddr_in udp_addr{};
  if (!telemetry_udp.empty()) {
    std::string host = "127.0.0.1";
    std::string port_s = telemetry_udp;
    const size_t colon = telemetry_udp.rfind(':');
    if (colon != std::string::npos) {
      host = telemetry_udp.substr(0, colon);
      port_s = telemetry_udp.substr(colon + 1);
    }
    const int port = std::atoi(port_s.c_str());
    if (port <= 0 || port > 65535) {
      std::fprintf(stderr, "invalid --telemetry-udp %s\n", telemetry_udp.c_str());
      return 2;
    }
    std::memset(&udp_addr, 0, sizeof udp_addr);
    udp_addr.sin_family = AF_INET;
    udp_addr.sin_port = htons(static_cast<std::uint16_t>(port));
    if (::inet_pton(AF_INET, host.c_str(), &udp_addr.sin_addr) != 1) {
      std::fprintf(stderr, "invalid IPv4 host in --telemetry-udp: %s\n", host.c_str());
      return 2;
    }
    udp_fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (udp_fd >= 0) {
      const int fl = ::fcntl(udp_fd, F_GETFL, 0);
      if (fl >= 0) ::fcntl(udp_fd, F_SETFL, fl | O_NONBLOCK);
      pf::log(pf::Level::Info, "128-B UDP telemetry active -> %s:%d", host.c_str(), port);
    } else {
      pf::log(pf::Level::Warn, "UDP telemetry socket creation failed: %s", std::strerror(errno));
    }
  }

  CorrelationAwareRetry lib;
  if (!library.empty()) {
    if (lib.load(library)) pf::log(pf::Level::Info, "failure library loaded: %zu entries", lib.lib.size());
    else pf::log(pf::Level::Warn, "failure library %s not found; starting empty", library.c_str());
  }
  S.lib_entries = lib.lib.size();
  NaiveRetry naive;

  // The pristine built-in task; a plan is validated against make_task's names (dry apply_plan on a copy).
  {
    PushSim2D proto(0, SimConfig{});
    S.task_proto = make_task(proto, 0);
  }

  // Configure latency deadline before starting the control-surface thread so status_text() never races with it.
  S.lat.set_deadline(period_ns / 2);    // a release later than half a period counts as a deadline miss

  pf::ControlSurface ctl(mount, {[&] { return status_text(period_ns, S.lib_entries.load(), library); }, events_text, handle_command});
  std::string err;
  if (!ctl.start(&err)) pf::log(pf::Level::Warn, "control surface unavailable: %s", err.c_str());

  if (ham) {
    if (pf::watchdog_attach("relmw_supervisor", heartbeat_period_ns, 3, 10, &err))
      pf::log(pf::Level::Info, "HAM heartbeat attached (%lld ms)", (long long)(heartbeat_period_ns / 1000000));
    else pf::log(pf::Level::Warn, "HAM attach failed: %s", err.c_str());
  }
  std::int64_t budget = period_ns / 2;
  if (!pf::set_thread_sched(sched, prio, 10, budget, period_ns, &err))
    pf::log(pf::Level::Warn, "set_thread_sched(%s,%d) failed: %s (continuing at default priority)", sched.c_str(), prio, err.c_str());

  // Pin the CONTROL thread only (the control-surface service thread was created earlier and stays on the default
  // affinity). Warn and continue on failure.
  if (!cluster.empty()) {
    std::string ce;
    if (pf::set_thread_cluster(cluster, &ce)) { std::lock_guard<std::mutex> g(S.mu); S.cluster = cluster; }
    else pf::log(pf::Level::Warn, "set_thread_cluster(%s) failed: %s (continuing on default affinity)",
                 cluster.c_str(), ce.c_str());
  }
  { std::lock_guard<std::mutex> g(S.mu); S.affinity = pf::thread_affinity_text(); }
  if (!plan_flag.empty()) {
    std::vector<std::string> items;
    std::string pe;
    std::vector<Subtask> dry;
    { std::lock_guard<std::mutex> g(S.mu); dry = S.task_proto; }
    if (!parse_plan(plan_flag, items, &pe) || !apply_plan(dry, items, &pe))
      pf::log(pf::Level::Warn, "--plan %s rejected: %s (using the built-in order)", plan_flag.c_str(), pe.c_str());
    else { std::lock_guard<std::mutex> g(S.mu); S.plan = plan_flag; }
  }

  pf::PeriodicTimer timer(period_ns);
  RealtimeRobot robot(timer, &telemetry_ring, udp_fd, udp_addr);

  // Robot link state: the driver process (remote mode) or the in-process simulator (default).
  std::unique_ptr<RobotTransport> transport;
  std::unique_ptr<RemoteRobot> remote;
  ExperimentConfig ecfg;

  auto connect_remote = [&]() -> bool {
    std::string e;
    std::unique_ptr<RobotTransport> t = robot_connect(robot_path, &e);
    if (!t) { pf::log(pf::Level::Error, "robot_connect(%s) failed: %s", robot_path.c_str(), e.c_str()); return false; }
    try {
      remote = std::make_unique<RemoteRobot>(*t);   // hello() throws on version mismatch
    } catch (const RobotLinkError& ex) {
      pf::log(pf::Level::Error, "robot handshake(%s) failed: %s", robot_path.c_str(), ex.what());
      return false;
    }
    transport = std::move(t);
    return true;
  };

  // Reconnect after a link loss: retry every 200 ms, heartbeat still beating, honour quit.
  auto wait_robot = [&]() -> bool {
    for (;;) {
      if (connect_remote()) return true;
      for (int k = 0; k < 20; ++k) {
        if (should_quit()) { S.quit = true; return false; }
        heartbeat_if_due();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    }
  };

  if (robot_mode) {
    if (!wait_robot()) {
      pf::log(pf::Level::Error, "no robot driver at %s; exit", robot_path.c_str());
      if (udp_fd >= 0) ::close(udp_fd);
      ctl.stop();
      return 1;
    }
    { std::lock_guard<std::mutex> g(S.mu); S.robot_desc = robot_path; }
  }

  for (int n = 0; (episodes <= 0 || n < episodes) && !should_quit(); ++n) {
    while (true) {
      {
        std::lock_guard<std::mutex> g(S.mu);
        if (!S.paused || should_quit()) break;
      }
      timer.wait_tick();
      ctl.publish();
      heartbeat_if_due();
    }
    if (should_quit()) break;
    int ep = 1000 + n;
    SimConfig sc;
    std::string arm;
    {
      std::lock_guard<std::mutex> g(S.mu);
      sc.field_faults = S.force_fault != -1;
      if (S.force_fault >= 0) sc.force_fault = S.force_fault;
      arm = S.arm;
    }
    EpisodeReport rep;
    bool gt = false;
    Fault fault = Fault::None;
    long sim_ticks = 0;
    bool done = false;
    // The failure library learns DURING an episode. If the driver dies mid-episode, the re-run of the same seed must
    // start from the library as it was before the lost attempt, otherwise remote and in-process runs diverge.
    const auto lib_before = lib.lib;
    while (!done && !should_quit()) {
      // Clear non-owning episode telemetry pointers before starting/retrying so catch() never dereferences freed stack objects.
      robot.clear_telemetry_targets();
      // Bind this episode's robot source: the in-process simulator, or a fresh Reset on the driver.
      std::unique_ptr<PushSim2D> sim;                 // local mode only
      RobotAdapter* dev = nullptr;
      TruthSensor* truth = nullptr;
      try {
        if (robot_mode) {
          fault = remote->reset(static_cast<std::uint64_t>(ep), sc);
          dev = remote.get();
          truth = remote.get();
        } else {
          sim = std::make_unique<PushSim2D>(ep, sc);
          fault = sim->fault();
          dev = sim.get();
          truth = sim.get();
        }
        robot.bind(*dev,
                   [&, robot_mode] {
                     if (robot_mode) remote->knock(0, Vec2{0.0, -0.10});
                     else sim->knock(0, Vec2{0.0, -0.10});
                     std::lock_guard<std::mutex> g(S.mu);
                     push_event("CTL knock: cube A displaced 10 cm");
                   },
                   [&, robot_mode]() -> long {
                     return robot_mode ? remote->last_ticks() : sim->ticks();
                   });
        PolicyKind pol_kind_now;
        bool shield_now;
        CellPreset preset_now;
        {
          std::lock_guard<std::mutex> g(S.mu);
          pol_kind_now = S.policy_kind;
          shield_now = S.shield_on;
          preset_now = S.preset;
        }
        ScriptedPushPolicy scripted_pol(ecfg.policy_bias_std);
        TinyMLPPolicy mlp_pol(
            pol_kind_now == PolicyKind::TinyMLP_Q12 ? MLPInferenceMode::FixedQ12 : MLPInferenceMode::Float32,
            pol_kind_now == PolicyKind::Scripted ? ecfg.policy_bias_std : 0.12);
        scripted_pol.new_episode(ep);
        mlp_pol.new_episode(ep);
        Policy& pol = (pol_kind_now == PolicyKind::Scripted) ? static_cast<Policy&>(scripted_pol)
                                                             : static_cast<Policy&>(mlp_pol);
        SafetyShield ep_shield(preset_now == CellPreset::MedicalVial ? SafetyEnvelope::medical_surgical_fixture()
                                                                     : SafetyEnvelope::industrial_default());
        ShieldedRobotAdapter shielded_robot(robot, ep_shield, shield_now);
        const bool use_shield_adapter = (shield_now || preset_now == CellPreset::MedicalVial);
        RobotAdapter& active_robot = use_shield_adapter
                                         ? static_cast<RobotAdapter&>(shielded_robot)
                                         : static_cast<RobotAdapter&>(robot);
        // RAII guard declared AFTER ep_shield & shielded_robot so it clears robot's raw pointers BEFORE they unwind.
        struct TelemetryTargetGuard {
          RealtimeRobot& r;
          ~TelemetryTargetGuard() noexcept { r.clear_telemetry_targets(); }
        } tel_guard{robot};
        robot.set_telemetry_target(ep, arm_id_of(arm), static_cast<std::uint8_t>(pol_kind_now), shield_now,
                                   use_shield_adapter ? &ep_shield : nullptr,
                                   use_shield_adapter ? &shielded_robot : nullptr);
        MiddlewareConfig mc;
        mc.max_retries = arm == "none" ? 0 : 3;
        mc.seed = ep;
        RetryPolicy* rp = arm == "mw" ? (RetryPolicy*)&lib : (RetryPolicy*)&naive;
        {
          std::lock_guard<std::mutex> g(S.mu);
          S.cur_ep = ep; S.cur_fault = to_string(fault);
          push_event("EPISODE " + std::to_string(ep) + " start arm=" + arm + " fault=" + S.cur_fault);
        }
        // Reviewer fix: the middleware must drive the RealtimeRobot wrapper (timer pacing, latency histogram, knock,
        // heartbeat), never the raw device; T8 had passed *dev here, which silently bypassed the real-time loop.
        ReliabilityMiddleware mw(pol, active_robot, rp, mc, [&](const Event& e) {
          char line[256];
          std::snprintf(line, sizeof line, "ep=%d tick=%ld %s %s attempt=%d strategy=%s mode=%s%s", ep, robot.robot_ticks(), to_string(e.type),
                        e.subtask.c_str(), e.attempt, e.strategy.c_str(), to_string(e.mode), e.correlated ? " (correlated)" : "");
          pf::log(e.type == EventType::Escalate ? pf::Level::Warn : pf::Level::Info, "%s", line);
          const std::uint8_t sub_id = (e.subtask == "push_B") ? 1u : 0u;
          robot.set_telemetry_context(sub_id, static_cast<std::uint8_t>(std::max(0, e.attempt)),
                                      strategy_to_id(e.strategy.c_str()), static_cast<std::uint8_t>(e.mode), e.correlated);
          std::uint32_t rec_cnt = 0;
          {
            std::lock_guard<std::mutex> g(S.mu);
            if (!e.subtask.empty()) S.cur_subtask = e.subtask;
            S.cur_attempt = e.attempt;
            if (!e.strategy.empty()) S.cur_strategy = e.strategy;
            push_event(line);
            rec_cnt = static_cast<std::uint32_t>(S.robot_link_errors);
          }
          if (e.type == EventType::SubtaskOk || e.type == EventType::EpisodeDone) {
            const std::uint16_t fl = (e.type == EventType::SubtaskOk) ? kTelSubtaskSuccess : kTelEpisodeDone;
            robot.emit_telemetry(robot.get_obs(), robot.robot_pose(), pf::now_ns(), 0, 0, rec_cnt, fl);
          }
        });
        auto task = make_task(*truth, ep);
        {
          std::lock_guard<std::mutex> g(S.mu);
          if (!S.plan.empty()) {   // default plan: apply_plan is not called, behavior stays identical
            std::vector<std::string> items;
            std::string pe;
            if (!parse_plan(S.plan, items, &pe) || !apply_plan(task, items, &pe))
              pf::log(pf::Level::Warn, "plan \"%s\" no longer valid: %s (using the built-in order)",
                      S.plan.c_str(), pe.c_str());
          }
        }
        rep = mw.run(task);
        if (shield_now || preset_now == CellPreset::MedicalVial) {
          std::lock_guard<std::mutex> g(S.mu);
          if (shield_now && ep_shield.stats().interventions > 0) {
            S.shield_interventions += ep_shield.stats().interventions;
            push_event("SHIELD_INTERVENTION pulses=" + std::to_string(ep_shield.stats().interventions));
          }
          S.zone_intrusions += shielded_robot.zone_intrusions();
        }
        gt = true;
        // Ground truth scores only the planned objects: the middleware's FINAL CHECK re-verifies exactly the
        // subtasks in the (possibly filtered) task vector, so the end-of-episode score must match the plan.
        for (int i = 0; i < kNumObjects; ++i) {
          bool wanted = false;
          for (auto& st : task) if (st.name == std::string("push_") + object_name(i)) wanted = true;
          if (wanted) gt = gt && oracle_verdict(truth->truth(), i).ok;
        }
        sim_ticks = robot.robot_ticks();
        done = true;
      } catch (const RobotLinkError& e) {
        // Process-level recovery: the driver process died with the robot state. Do not count the episode,
        // reconnect, and re-run the SAME episode seed from the start (task-level recovery is the
        // middleware's own rollback/retry, which stays untouched).
        pf::log(pf::Level::Error, "robot link lost: %s", e.what());
        std::uint32_t rec_cnt = 0;
        {
          std::lock_guard<std::mutex> g(S.mu);
          push_event("ROBOT LINK LOST");
          ++S.robot_link_errors;
          rec_cnt = static_cast<std::uint32_t>(S.robot_link_errors);
        }
        robot.emit_telemetry(Obs{}, Vec2{0.0, 0.0}, pf::now_ns(), 0, 0, rec_cnt, kTelRobotLinkLost);
        lib.lib = lib_before;       // undo what the lost attempt taught the library
        remote.reset();
        transport.reset();
        if (!wait_robot()) break;   // quit during reconnect
        robot.emit_telemetry(Obs{}, Vec2{0.0, 0.0}, pf::now_ns(), 0, 0, rec_cnt, kTelRobotReconnected);
      }
    }
    if (should_quit()) break;
    {
      std::lock_guard<std::mutex> g(S.mu);
      ++S.episodes; S.success += gt; S.recovered += (gt && rep.n_failures() > 0);
      S.failures_detected += rep.n_failures() > 0; S.escalated += rep.abort_reason == "escalate_to_operator";
      push_event("EPISODE " + std::to_string(ep) + (gt ? " SUCCESS" : " FAILED (" + rep.abort_reason + ")"));
    }
    pf::log(pf::Level::Info, "episode %d fault=%s arm=%s -> %s (failures=%d, ticks=%ld)", ep, to_string(fault), arm.c_str(),
            gt ? "SUCCESS" : "FAILED", rep.n_failures(), sim_ticks);
    if (!library.empty() && arm == "mw") {  // persist the failure library atomically: tmp write + rename
      const std::string tmp = library + ".tmp";
      if (!lib.save(tmp)) pf::log(pf::Level::Warn, "failed to save failure library to %s", tmp.c_str());
      else if (std::rename(tmp.c_str(), library.c_str()) != 0)
        pf::log(pf::Level::Warn, "failed to install failure library %s: %s", library.c_str(), std::strerror(errno));
    }
    S.lib_entries = lib.lib.size();
    ctl.publish();
  }
  std::string st = status_text(period_ns, S.lib_entries.load(), library);
  std::printf("%s", st.c_str());
  if (!report.empty()) {
    std::lock_guard<std::mutex> g(S.mu);
    std::ofstream f(report);
    f << "{\"platform\":\"" << platform_name() << "\",\"arm\":\"" << S.arm << "\",\"period_ns\":" << period_ns
      << ",\"sched\":\"" << sched << "\",\"priority\":" << prio << ",\"cluster\":\"" << S.cluster
      << "\",\"episodes\":" << S.episodes << ",\"success\":" << S.success
      << ",\"recovered\":" << S.recovered << ",\"escalated\":" << S.escalated << ",\"ticks\":" << S.ticks
      << ",\"release_latency\":" << S.lat.to_json() << ",\"release_bins\":" << S.lat.bins_json()
      << ",\"compute_per_tick\":" << S.compute.to_json() << "}\n";
  }
  if (!telemetry_bin.empty()) {
    if (!telemetry_ring.save_binary(telemetry_bin.c_str()))
      pf::log(pf::Level::Warn, "failed to save telemetry ring to %s", telemetry_bin.c_str());
  }
  if (udp_fd >= 0) ::close(udp_fd);
  // Grace window so a client issuing `quit` via ctl can read back the "OK quit" reply before /dev/relmw detaches.
  if (S.quit.load()) std::this_thread::sleep_for(std::chrono::milliseconds(40));
  ctl.stop();
  pf::log(pf::Level::Info, "relmw_supervisor exit (telemetry_frames=%u)", telemetry_ring.total_emitted());
  return 0;
}
