// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 elidot
// QNX resource manager exposing the reliability supervisor as files under /dev/relmw:
//   /dev/relmw/status  (read)  : live counters, current subtask, control-loop latency p50/p99/max
//   /dev/relmw/events  (read)  : last N middleware events (VERIFY_FAIL, ROLLBACK, RETRY, ESCALATE ...)
//   /dev/relmw/ctl     (write) : one-line commands, e.g. `echo "fault percep_bias" > /dev/relmw/ctl`
// Any process (shell, HMI, a cell controller) talks to the supervisor through plain open/read/write,
// i.e. QNX native message passing (_IO_READ/_IO_WRITE) handled by this dispatch loop.
// Checked against QNX SDP 8.0 docs (2026-11-10): resmgr_attach, iofunc_func_init, iofunc_attr_init,
// dispatch_create_channel, dispatch_destroy, dispatch_context_alloc/block/handler,
// iofunc_read_verify/write_verify, _IO_READ_GET_NBYTES, resmgr_msgget, MsgReply.
// Needs PROCMGR_AID_PATHSPACE (root on the mkqnximage target).
#ifdef __QNX__
#include "relmw/platform.hpp"
#include <algorithm>
#include <atomic>
#include <deque>
#include <errno.h>
#include <mutex>
#include <pthread.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/neutrino.h>
#include <sys/resmgr.h>
#include <sys/stat.h>
#include <type_traits>
#include <unordered_map>

namespace relmw::platform {

namespace {
constexpr int kStopPulseCode = _PULSE_CODE_MINAVAIL + 1;
constexpr size_t kMaxOcbSnapshots = 64;

template <typename T>
inline bool is_negative_len(T v) noexcept {
  if constexpr (std::is_signed_v<T>) {
    return v < 0;
  } else {
    (void)v;
    return false;
  }
}
}  // namespace

struct ControlSurface::Impl {
  ControlSurface* self = nullptr;
  int chid = -1;
  int stop_coid = -1;
  dispatch_t* dpp = nullptr;
  resmgr_connect_funcs_t connect_funcs;
  resmgr_io_funcs_t io_funcs;
  iofunc_attr_t attr_status, attr_events, attr_ctl;
  int id_status = -1, id_events = -1, id_ctl = -1;
  pthread_t thread{};
  bool thread_started = false;
  std::atomic<bool> running{false};
  std::mutex io_mu;
  std::string last_reply;
  std::unordered_map<const void*, std::string> ocb_snaps;
  std::deque<const void*> ocb_order;
};

static std::atomic<ControlSurface::Impl*> g_impl{nullptr};   // one control surface per process

static int relmw_io_read(resmgr_context_t* ctp, io_read_t* msg, RESMGR_OCB_T* ocb) {
  int status = iofunc_read_verify(ctp, msg, ocb, nullptr);
  if (status != EOK) return status;
  if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
  ControlSurface::Impl* im = g_impl.load();
  if (!im) return EBADF;

  const bool is_status = (ocb->attr == &im->attr_status);
  const bool is_events = (ocb->attr == &im->attr_events);

  // Fetch fresh status/events outside io_mu when starting at offset 0 so each client OCB keeps an
  // isolated snapshot without nesting io_mu with supervisor Shared::mu.
  std::string fresh;
  if (ocb->offset == 0 && (is_status || is_events) && im->self) {
    fresh = is_status ? im->self->hooks_status() : im->self->hooks_events();
  }

  std::string slice;
  {
    std::lock_guard<std::mutex> lk(im->io_mu);
    if (ocb->offset == 0) {
      if (!is_status && !is_events) fresh = im->last_reply;
      auto it = im->ocb_snaps.find(ocb);
      if (it == im->ocb_snaps.end()) {
        if (im->ocb_snaps.size() >= kMaxOcbSnapshots && !im->ocb_order.empty()) {
          im->ocb_snaps.erase(im->ocb_order.front());
          im->ocb_order.pop_front();
        }
        im->ocb_order.push_back(ocb);
        im->ocb_snaps.emplace(ocb, std::move(fresh));
      } else {
        it->second = std::move(fresh);
      }
    }
    auto it = im->ocb_snaps.find(ocb);
    if (it != im->ocb_snaps.end() && ocb->offset >= 0) {
      const size_t off = static_cast<size_t>(ocb->offset);
      const size_t len = it->second.size();
      const size_t nleft = off < len ? len - off : 0;
      const size_t req = _IO_READ_GET_NBYTES(msg);
      const size_t nbytes = nleft < req ? nleft : req;
      if (nbytes > 0) slice.assign(it->second.data() + off, nbytes);
    }
  }

  const size_t nbytes = slice.size();
  if (nbytes > 0) {
    MsgReply(ctp->rcvid, static_cast<long>(nbytes), slice.data(), nbytes);
    ocb->offset += static_cast<off_t>(nbytes);
    ocb->attr->flags |= IOFUNC_ATTR_ATIME;
  } else {
    MsgReply(ctp->rcvid, 0, nullptr, 0);
  }
  return _RESMGR_NOREPLY;
}

static int relmw_io_write(resmgr_context_t* ctp, io_write_t* msg, RESMGR_OCB_T* ocb) {
  int status = iofunc_write_verify(ctp, msg, ocb, nullptr);
  if (status != EOK) return status;
  if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
  ControlSurface::Impl* im = g_impl.load();
  if (!im) return EBADF;
  if (ocb->attr != &im->attr_ctl) return EROFS;
  size_t nbytes = _IO_WRITE_GET_NBYTES(msg);
  // Guard against signed negative srcmsglen/offset and unsigned underflow before subtraction.
  if (is_negative_len(ctp->info.srcmsglen) || is_negative_len(ctp->offset)) return EBADMSG;
  const size_t src_len = static_cast<size_t>(ctp->info.srcmsglen);
  const size_t off = static_cast<size_t>(ctp->offset);
  if (off > src_len || src_len - off < sizeof(io_write_t)) return EBADMSG;
  if (nbytes > src_len - off - sizeof(io_write_t)) return EBADMSG;
  char buf[512];
  size_t n = nbytes < sizeof buf - 1 ? nbytes : sizeof buf - 1;   // commands are one short line; longer input is truncated
  ssize_t got = resmgr_msgget(ctp, buf, n, sizeof(msg->i));
  if (got == -1) return errno;
  buf[got] = '\0';
  std::string line(buf);
  while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == ' ')) line.pop_back();
  if (im->self) {
    std::string reply = im->self->hooks_command(line) + "\n";
    std::lock_guard<std::mutex> lk(im->io_mu);
    im->last_reply = std::move(reply);
  }
  _IO_SET_WRITE_NBYTES(ctp, nbytes);
  if (nbytes) ocb->attr->flags |= IOFUNC_ATTR_MTIME | IOFUNC_ATTR_CTIME;
  return _RESMGR_NPARTS(0);
}

static int relmw_io_close_ocb(resmgr_context_t*, void*, RESMGR_OCB_T* ocb) {
  ControlSurface::Impl* im = g_impl.load();
  if (im && ocb) {
    std::lock_guard<std::mutex> lk(im->io_mu);
    im->ocb_snaps.erase(ocb);
    im->ocb_order.erase(std::remove(im->ocb_order.begin(), im->ocb_order.end(), ocb), im->ocb_order.end());
  }
  return EOK;
}

static void* service_thread(void* arg) {
  auto* im = static_cast<ControlSurface::Impl*>(arg);
  dispatch_context_t* ctp = dispatch_context_alloc(im->dpp);
  while (im->running.load() && ctp) {
    dispatch_context_t* r = dispatch_block(ctp);
    if (!r) {
      if (errno == EINTR && im->running.load()) continue;
      break;
    }
    ctp = r;
    if (!im->running.load()) break;
    dispatch_handler(ctp);
  }
  if (ctp) dispatch_context_free(ctp);
  return nullptr;
}

ControlSurface::ControlSurface(std::string mount_point, ControlHooks hooks)
    : mount_(std::move(mount_point)), hooks_(std::move(hooks)), impl_(new Impl) {
  impl_->self = this;
}

ControlSurface::~ControlSurface() { stop(); delete impl_; }

bool ControlSurface::start(std::string* err) {
  g_impl.store(impl_);
  impl_->chid = ChannelCreate(_NTO_CHF_UNBLOCK | _NTO_CHF_DISCONNECT);
  if (impl_->chid == -1) {
    if (err) *err = strerror(errno);
    g_impl.store(nullptr);
    return false;
  }
  impl_->dpp = dispatch_create_channel(impl_->chid, 0);
  if (!impl_->dpp) {
    if (err) *err = strerror(errno);
    stop();
    return false;
  }
  impl_->stop_coid = ConnectAttach(0, 0, impl_->chid, _NTO_SIDE_CHANNEL, 0);
  resmgr_attr_t rattr;
  memset(&rattr, 0, sizeof rattr);
  rattr.nparts_max = 1;
  rattr.msg_max_size = 2048;
  iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &impl_->connect_funcs, _RESMGR_IO_NFUNCS, &impl_->io_funcs);
  impl_->io_funcs.read = relmw_io_read;
  impl_->io_funcs.read64 = relmw_io_read;    // 8.0: _IO_READ64 is routed to read64 (sample in "Writing a Resource Manager")
  impl_->io_funcs.write = relmw_io_write;
  impl_->io_funcs.write64 = relmw_io_write;  // likewise for _IO_WRITE64
  impl_->io_funcs.close_ocb = relmw_io_close_ocb;
  iofunc_attr_init(&impl_->attr_status, S_IFNAM | 0444, nullptr, nullptr);
  iofunc_attr_init(&impl_->attr_events, S_IFNAM | 0444, nullptr, nullptr);
  iofunc_attr_init(&impl_->attr_ctl, S_IFNAM | 0666, nullptr, nullptr);
  impl_->id_status = resmgr_attach(impl_->dpp, &rattr, (mount_ + "/status").c_str(), _FTYPE_ANY, 0,
                                   &impl_->connect_funcs, &impl_->io_funcs, &impl_->attr_status);
  impl_->id_events = resmgr_attach(impl_->dpp, &rattr, (mount_ + "/events").c_str(), _FTYPE_ANY, 0,
                                   &impl_->connect_funcs, &impl_->io_funcs, &impl_->attr_events);
  impl_->id_ctl = resmgr_attach(impl_->dpp, &rattr, (mount_ + "/ctl").c_str(), _FTYPE_ANY, 0,
                                &impl_->connect_funcs, &impl_->io_funcs, &impl_->attr_ctl);
  if (impl_->id_status == -1 || impl_->id_events == -1 || impl_->id_ctl == -1) {
    if (err) *err = std::string("resmgr_attach: ") + strerror(errno) + " (needs PROCMGR_AID_PATHSPACE / root)";
    stop();
    return false;
  }
  impl_->running.store(true);
  if (pthread_create(&impl_->thread, nullptr, service_thread, impl_) != EOK) {
    impl_->running.store(false);
    if (err) *err = "pthread_create failed";
    stop();
    return false;
  }
  impl_->thread_started = true;
  log(Level::Info, "resource manager up at %s/{status,events,ctl}", mount_.c_str());
  return true;
}

void ControlSurface::stop() {
  if (!impl_) return;
  impl_->running.store(false);
  if (impl_->thread_started) {
    if (impl_->stop_coid != -1) {
      MsgSendPulse(impl_->stop_coid, -1, kStopPulseCode, 0);
    }
    pthread_join(impl_->thread, nullptr);
    impl_->thread_started = false;
  }
  if (impl_->stop_coid != -1) {
    ConnectDetach(impl_->stop_coid);
    impl_->stop_coid = -1;
  }
  if (impl_->dpp) {
    if (impl_->id_status != -1) { resmgr_detach(impl_->dpp, impl_->id_status, _RESMGR_DETACH_ALL); impl_->id_status = -1; }
    if (impl_->id_events != -1) { resmgr_detach(impl_->dpp, impl_->id_events, _RESMGR_DETACH_ALL); impl_->id_events = -1; }
    if (impl_->id_ctl != -1) { resmgr_detach(impl_->dpp, impl_->id_ctl, _RESMGR_DETACH_ALL); impl_->id_ctl = -1; }
    dispatch_destroy(impl_->dpp);
    impl_->dpp = nullptr;
  }
  if (impl_->chid != -1) {
    ChannelDestroy(impl_->chid);
    impl_->chid = -1;
  }
  g_impl.store(nullptr);
}

void ControlSurface::publish() {}

}  // namespace relmw::platform
#endif  // __QNX__
