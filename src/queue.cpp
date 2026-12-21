#include <huxerui/alphavideo.h>

#include <huxerui/lifecycle.h>
#include <huxerui/state.h>
#include <huxerui/task.h>

#include <algorithm>
#include <map>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace huxerui::alphavideo {

namespace {

struct QueueEntry {
  AlphaVideoQueueItem item;
  std::uint64_t sequence = 0;
};

} // namespace

class AlphaVideoQueue::Impl final : public std::enable_shared_from_this<Impl> {
public:
  Impl(TaskScope tasks, AlphaVideoQueueOptions options)
      : tasks_(std::move(tasks)),
        options_(std::move(options)),
        owner_thread_(std::this_thread::get_id()) {}

  ~Impl() { Close(); }

  void CheckThread() const {
    if (std::this_thread::get_id() != owner_thread_) {
      throw std::logic_error("HuxerUI AlphaVideoQueue requires its owning UI thread");
    }
  }

  bool HasOpenedOnce() const noexcept { return opened_once_; }

  void EnsureOpen() {
    CheckThread();
    if (!open_ && !closed_ && !opened_once_) {
      Open(true);
    }
  }

  void Open(bool bind_states_later) {
    CheckThread();
    if (open_ || closed_ || opened_once_) {
      return;
    }
    opened_once_ = true;
    slots_[0] = AlphaVideoController::Create(options_.controller_options);
    if (options_.enable_prewarm_slot) {
      slots_[1] = AlphaVideoController::Create(options_.controller_options);
    }
    active_slot_ = 0;
    if (!bind_states_later) {
      observed_status_ = State<AlphaVideoQueueStatus>(status_);
      observed_active_controller_ = State<AlphaVideoController>(slots_[0]);
      observed_active_view_options_ = State<std::optional<AlphaVideoViewOptions>>(std::nullopt);
    } else {
      SyncObservedStates();
    }
    open_ = true;
    AttachSlotListeners(0);
    if (options_.enable_prewarm_slot) {
      AttachSlotListeners(1);
    }
  }

  void BindObservedStates(
      State<AlphaVideoQueueStatus> status_state,
      State<AlphaVideoController> controller_state,
      State<std::optional<AlphaVideoViewOptions>> options_state) {
    observed_status_ = std::move(status_state);
    observed_active_controller_ = std::move(controller_state);
    observed_active_view_options_ = std::move(options_state);
  }

  bool IsOpen() const noexcept { return open_; }

  void Close() noexcept {
    closed_ = true;
    if (!open_) {
      return;
    }
    open_ = false;
    pending_.clear();
    active_entry_.reset();
    prewarmed_entry_.reset();
    for (int i = 0; i < 2; ++i) {
      completed_subs_[i].Cancel();
      error_subs_[i].Cancel();
      if (slots_[i].IsOpen()) {
        slots_[i].Close();
      }
      slots_[i] = AlphaVideoController{};
    }
    status_ = AlphaVideoQueueStatus{};
    SyncObservedStates();
  }

  bool Enqueue(AlphaVideoQueueItem item) {
    CheckThread();
    if (item.iterations == 0) {
      throw std::invalid_argument("AlphaVideoQueueItem::iterations must be at least 1");
    }
    EnsureOpen();
    if (!open_) {
      return false;
    }
    QueueEntry entry{std::move(item), ++next_sequence_};
    if (!active_entry_) {
      StartActiveEntry(std::move(entry), /*from_prewarm_slot=*/false);
      return true;
    }

    if (pending_.size() >= options_.max_queue_size) {
      switch (options_.overflow_policy) {
      case QueueOverflowPolicy::DropNewest:
        ++status_.dropped_count;
        SyncObservedStates();
        return false;
      case QueueOverflowPolicy::DropOldest: {
        // Drop the oldest entry among the lowest priority items to keep higher-priority effects intact.
        auto victim = FindLowestPriorityOldest();
        pending_.erase(victim);
        ++status_.dropped_count;
        break;
      }
      case QueueOverflowPolicy::DropLowestPriority: {
        auto victim = FindLowestPriorityOldest();
        if (entry.item.priority <= victim->item.priority) {
          ++status_.dropped_count;
          SyncObservedStates();
          return false;
        }
        pending_.erase(victim);
        ++status_.dropped_count;
        break;
      }
      }
    }

    InsertPendingSorted(std::move(entry));
    RefreshPrewarmSlot();
    SyncObservedStates();
    return true;
  }

  bool SkipCurrent() {
    CheckThread();
    if (!open_ || !active_entry_) {
      return false;
    }
    slots_[active_slot_].Stop(true);
    AdvanceToNext();
    return true;
  }

  void ClearPending() {
    CheckThread();
    if (!open_) {
      return;
    }
    pending_.clear();
    ClearPrewarmSlot();
    SyncObservedStates();
  }

  void StopAll() {
    CheckThread();
    if (!open_) {
      return;
    }
    pending_.clear();
    ClearPrewarmSlot();
    active_entry_.reset();
    slots_[active_slot_].Clear();
    status_.is_playing = false;
    status_.active_item_id.clear();
    status_.pending_count = 0;
    SyncObservedStates();
  }

  AlphaVideoQueueStatus Status() const {
    CheckThread();
    if (observed_status_.IsValid()) {
      AlphaVideoQueueStatus current = observed_status_;
      return current;
    }
    return status_;
  }

  AlphaVideoController ActiveController() const {
    CheckThread();
    if (observed_active_controller_.IsValid()) {
      AlphaVideoController current = observed_active_controller_;
      return current;
    }
    return slots_[active_slot_];
  }

  std::optional<AlphaVideoViewOptions> ActiveViewOptions() const {
    CheckThread();
    if (observed_active_view_options_.IsValid()) {
      std::optional<AlphaVideoViewOptions> current = observed_active_view_options_;
      return current;
    }
    return active_entry_ ? active_entry_->item.view_options : std::nullopt;
  }

  AlphaVideoSubscription SubscribeItemStarted(std::function<void(const std::string&)> handler) {
    return AddSubscription(started_handlers_, std::move(handler), "started");
  }

  AlphaVideoSubscription SubscribeItemCompleted(std::function<void(const std::string&)> handler) {
    return AddSubscription(completed_handlers_, std::move(handler), "completed");
  }

  AlphaVideoSubscription SubscribeItemError(
      std::function<void(const std::string&, const AlphaVideoError&)> handler) {
    return AddSubscription(error_handlers_, std::move(handler), "error");
  }

  AlphaVideoSubscription SubscribeDrained(std::function<void()> handler) {
    return AddSubscription(drained_handlers_, std::move(handler), "drained");
  }

private:
  template <class Map, class Handler>
  AlphaVideoSubscription AddSubscription(Map& map, Handler handler, const char* name) {
    CheckThread();
    if (!handler) {
      throw std::invalid_argument(std::string("HuxerUI AlphaVideoQueue ") + name + " handler must not be empty");
    }
    const auto id = ++next_subscription_;
    map.emplace(id, std::move(handler));
    std::weak_ptr<Impl> weak = shared_from_this();
    return AlphaVideoSubscription([weak, &map, id] {
      if (auto self = weak.lock()) {
        map.erase(id);
      }
    });
  }

  int PrewarmSlotIndex() const noexcept { return 1 - active_slot_; }

  std::vector<QueueEntry>::iterator FindLowestPriorityOldest() {
    return std::min_element(pending_.begin(), pending_.end(), [](const QueueEntry& a, const QueueEntry& b) {
      if (a.item.priority != b.item.priority) {
        return a.item.priority < b.item.priority;
      }
      return a.sequence < b.sequence;
    });
  }

  void InsertPendingSorted(QueueEntry entry) {
    auto pos = std::find_if(pending_.begin(), pending_.end(), [&entry](const QueueEntry& existing) {
      if (entry.item.priority != existing.item.priority) {
        return entry.item.priority > existing.item.priority;
      }
      return entry.sequence < existing.sequence;
    });
    pending_.insert(pos, std::move(entry));
  }

  void AttachSlotListeners(int slot_index) {
    std::weak_ptr<Impl> weak = shared_from_this();
    completed_subs_[slot_index] = slots_[slot_index].SubscribeCompleted([weak, slot_index] {
      if (auto self = weak.lock()) {
        self->OnSlotCompleted(slot_index);
      }
    });
    error_subs_[slot_index] = slots_[slot_index].SubscribeError([weak, slot_index](const AlphaVideoError& err) {
      if (auto self = weak.lock()) {
        self->OnSlotError(slot_index, err);
      }
    });
  }

  void OnSlotCompleted(int slot_index) {
    if (!open_ || slot_index != active_slot_ || !active_entry_) {
      return;
    }
    const std::string finished_id = active_entry_->item.id;
    EmitTo(completed_handlers_, finished_id);
    AdvanceToNext();
  }

  void OnSlotError(int slot_index, const AlphaVideoError& error) {
    if (!open_) {
      return;
    }
    if (slot_index == active_slot_ && active_entry_) {
      const std::string failed_id = active_entry_->item.id;
      EmitTo(error_handlers_, failed_id, error);
      if (error.fatal) {
        AdvanceToNext();
      }
    } else if (options_.enable_prewarm_slot && slot_index == PrewarmSlotIndex() && prewarmed_entry_) {
      // Prewarm failure: clear the prewarm slot; item stays in pending_ and will retry or report when promoted.
      if (error.fatal) {
        prewarmed_entry_.reset();
      }
    }
  }

  void StartActiveEntry(QueueEntry entry, bool from_prewarm_slot) {
    active_entry_ = std::move(entry);
    status_.is_playing = true;
    status_.active_item_id = active_entry_->item.id;
    status_.pending_count = pending_.size();

    if (!from_prewarm_slot) {
      slots_[active_slot_].Prepare(active_entry_->item.source);
    }
    slots_[active_slot_].Play(active_entry_->item.iterations);
    SyncObservedStates();
    EmitTo(started_handlers_, active_entry_->item.id);
    RefreshPrewarmSlot();
  }

  void AdvanceToNext() {
    if (pending_.empty()) {
      active_entry_.reset();
      ClearPrewarmSlot();
      status_.is_playing = false;
      status_.active_item_id.clear();
      status_.pending_count = 0;
      SyncObservedStates();
      EmitDrained();
      return;
    }

    QueueEntry next = std::move(pending_.front());
    pending_.erase(pending_.begin());

    if (options_.enable_prewarm_slot && prewarmed_entry_ && prewarmed_entry_->sequence == next.sequence &&
        slots_[PrewarmSlotIndex()].IsOpen()) {
      // Zero-flash dual-slot handoff: swap the already-prewarmed slot into active.
      const int old_active = active_slot_;
      active_slot_ = PrewarmSlotIndex();
      prewarmed_entry_.reset();
      slots_[old_active].Clear();
      StartActiveEntry(std::move(next), /*from_prewarm_slot=*/true);
      return;
    }

    ClearPrewarmSlot();
    StartActiveEntry(std::move(next), /*from_prewarm_slot=*/false);
  }

  void RefreshPrewarmSlot() {
    if (!options_.enable_prewarm_slot || !open_) {
      return;
    }
    if (pending_.empty()) {
      ClearPrewarmSlot();
      return;
    }
    const auto& head = pending_.front();
    if (prewarmed_entry_ && prewarmed_entry_->sequence == head.sequence) {
      return;
    }
    prewarmed_entry_ = head;
    slots_[PrewarmSlotIndex()].Prepare(head.item.source);
  }

  void ClearPrewarmSlot() {
    if (options_.enable_prewarm_slot && prewarmed_entry_) {
      prewarmed_entry_.reset();
      if (slots_[PrewarmSlotIndex()].IsOpen()) {
        slots_[PrewarmSlotIndex()].Clear();
      }
    }
  }

  void SyncObservedStates() {
    status_.pending_count = pending_.size();
    if (observed_status_.IsValid()) {
      try {
        observed_status_ = status_;
      } catch (...) {
      }
    }
    if (observed_active_controller_.IsValid()) {
      try {
        observed_active_controller_ = slots_[active_slot_];
      } catch (...) {
      }
    }
    if (observed_active_view_options_.IsValid()) {
      try {
        observed_active_view_options_ = active_entry_ ? active_entry_->item.view_options : std::nullopt;
      } catch (...) {
      }
    }
  }

  template <class Map, class... Args>
  void EmitTo(Map& handlers, Args... args) {
    if (handlers.empty()) {
      return;
    }
    std::vector<std::uint64_t> ids;
    ids.reserve(handlers.size());
    for (const auto& [id, fn] : handlers) {
      (void)fn;
      ids.push_back(id);
    }
    std::weak_ptr<Impl> weak = shared_from_this();
    tasks_.Post([weak, &handlers, ids = std::move(ids), args...] {
      for (auto id : ids) {
        auto self = weak.lock();
        if (!self || !self->open_) {
          return;
        }
        if (auto it = handlers.find(id); it != handlers.end()) {
          auto fn = it->second;
          fn(args...);
        }
      }
    });
  }

  void EmitDrained() {
    if (drained_handlers_.empty()) {
      return;
    }
    std::vector<std::uint64_t> ids;
    ids.reserve(drained_handlers_.size());
    for (const auto& [id, fn] : drained_handlers_) {
      (void)fn;
      ids.push_back(id);
    }
    std::weak_ptr<Impl> weak = shared_from_this();
    tasks_.Post([weak, ids = std::move(ids)] {
      for (auto id : ids) {
        auto self = weak.lock();
        if (!self || !self->open_) {
          return;
        }
        if (auto it = self->drained_handlers_.find(id); it != self->drained_handlers_.end()) {
          auto fn = it->second;
          fn();
        }
      }
    });
  }

  TaskScope tasks_;
  AlphaVideoQueueOptions options_;
  std::thread::id owner_thread_;

  AlphaVideoController slots_[2]{};
  AlphaVideoSubscription completed_subs_[2]{};
  AlphaVideoSubscription error_subs_[2]{};
  int active_slot_ = 0;

  std::optional<QueueEntry> active_entry_;
  std::optional<QueueEntry> prewarmed_entry_;
  std::vector<QueueEntry> pending_;
  std::uint64_t next_sequence_ = 0;

  AlphaVideoQueueStatus status_;
  State<AlphaVideoQueueStatus> observed_status_;
  State<AlphaVideoController> observed_active_controller_;
  State<std::optional<AlphaVideoViewOptions>> observed_active_view_options_;

  bool open_ = false;
  bool opened_once_ = false;
  bool closed_ = false;
  std::uint64_t next_subscription_ = 0;
  std::map<std::uint64_t, std::function<void(const std::string&)>> started_handlers_;
  std::map<std::uint64_t, std::function<void(const std::string&)>> completed_handlers_;
  std::map<std::uint64_t, std::function<void(const std::string&, const AlphaVideoError&)>> error_handlers_;
  std::map<std::uint64_t, std::function<void()>> drained_handlers_;
};

AlphaVideoQueue AlphaVideoQueue::Create(AlphaVideoQueueOptions options) {
  if (options.max_queue_size == 0) {
    throw std::invalid_argument("AlphaVideoQueueOptions::max_queue_size must be at least 1");
  }
  auto tasks = UseApplicationTaskScope();
  auto impl = std::make_shared<Impl>(std::move(tasks), std::move(options));
  impl->Open(false);
  return AlphaVideoQueue(std::move(impl));
}

bool AlphaVideoQueue::IsOpen() const noexcept {
  return impl_ && impl_->IsOpen();
}

void AlphaVideoQueue::Close() const noexcept {
  if (impl_) {
    impl_->Close();
  }
}

bool AlphaVideoQueue::Enqueue(AlphaVideoQueueItem item) const {
  return impl_ ? impl_->Enqueue(std::move(item)) : false;
}

bool AlphaVideoQueue::SkipCurrent() const {
  return impl_ ? impl_->SkipCurrent() : false;
}

void AlphaVideoQueue::ClearPending() const {
  if (impl_) {
    impl_->ClearPending();
  }
}

void AlphaVideoQueue::StopAll() const {
  if (impl_) {
    impl_->StopAll();
  }
}

AlphaVideoQueueStatus AlphaVideoQueue::Status() const {
  return impl_ ? impl_->Status() : AlphaVideoQueueStatus{};
}

AlphaVideoController AlphaVideoQueue::ActiveController() const {
  return impl_ ? impl_->ActiveController() : AlphaVideoController{};
}

std::optional<AlphaVideoViewOptions> AlphaVideoQueue::ActiveViewOptions() const {
  return impl_ ? impl_->ActiveViewOptions() : std::nullopt;
}

AlphaVideoSubscription AlphaVideoQueue::SubscribeItemStarted(std::function<void(const std::string&)> handler) const {
  if (!impl_) {
    throw std::logic_error("HuxerUI AlphaVideoQueue handle is empty");
  }
  return impl_->SubscribeItemStarted(std::move(handler));
}

AlphaVideoSubscription AlphaVideoQueue::SubscribeItemCompleted(std::function<void(const std::string&)> handler) const {
  if (!impl_) {
    throw std::logic_error("HuxerUI AlphaVideoQueue handle is empty");
  }
  return impl_->SubscribeItemCompleted(std::move(handler));
}

AlphaVideoSubscription AlphaVideoQueue::SubscribeItemError(
    std::function<void(const std::string&, const AlphaVideoError&)> handler) const {
  if (!impl_) {
    throw std::logic_error("HuxerUI AlphaVideoQueue handle is empty");
  }
  return impl_->SubscribeItemError(std::move(handler));
}

AlphaVideoSubscription AlphaVideoQueue::SubscribeDrained(std::function<void()> handler) const {
  if (!impl_) {
    throw std::logic_error("HuxerUI AlphaVideoQueue handle is empty");
  }
  return impl_->SubscribeDrained(std::move(handler));
}

AlphaVideoQueue UseAlphaVideoQueue(AlphaVideoQueueOptions options, const std::source_location& location) {
  if (options.max_queue_size == 0) {
    throw std::invalid_argument("AlphaVideoQueueOptions::max_queue_size must be at least 1");
  }
  auto tasks = UseTaskScope();
  auto status_state = UseState(AlphaVideoQueueStatus{}, location);
  auto controller_state = UseState(AlphaVideoController{}, location);
  auto options_state = UseState(std::optional<AlphaVideoViewOptions>{}, location);
  auto retained = UseState(std::make_shared<AlphaVideoQueue::Impl>(std::move(tasks), options), location);
  std::shared_ptr<AlphaVideoQueue::Impl> impl = retained;
  impl->BindObservedStates(status_state, controller_state, options_state);
  Lifecycle(
      [impl] {
        impl->EnsureOpen();
        return [impl] { impl->Close(); };
      },
      impl);
  return AlphaVideoQueue(std::move(impl));
}

[[huxerui::composable]]
View AlphaVideoQueueView(AlphaVideoQueue queue, AlphaVideoViewOptions default_options) {
  const auto active_controller = queue.ActiveController();
  const auto item_options = queue.ActiveViewOptions();
  return AlphaVideoView(active_controller, item_options.value_or(default_options));
}

} // namespace huxerui::alphavideo
