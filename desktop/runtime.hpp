#pragma once
#include "request.hpp"
#include "llm/runner.hpp"
#include <map>

namespace desktop {
class Window;
class Runtime final {
 public:
  explicit Runtime(Window& owner);
  ~Runtime();
  bool Busy() const { return !jobs.empty(); }
  void Cancel(const Id& id);
  void Review(bool send, bool compact, bool schedule = false);
  void Poll();
  void ConnectTools();
  bool TriggerDue();
  llm::ContextResult Context(const Id& id, bool leaf, bool tools, const Id& skill = {}) const;
  struct Job {
    Id target;
    llm::ResolvedConfig config;
    S key;
    S live;
    uint64_t parent_call = 0;
    bool scheduled = false, compact = false, auto_summary = false, plan = false, tools = false;
    std::filesystem::path workspace;
    llm::GlobalConfig global;
    uint64_t revision;
    S filename;
  };
  struct Alarm {
    Request request;
    S fingerprint;
  };
  bool plan = false;
  std::map<Id, Job> jobs;
  std::map<Id, Alarm> alarms;
  llm::RunManager manager;
  QSet<S> attachments;

 private:
  Window& window_;
  Session& session_;
  QTimer timer_;
  bool processing_ = false;
  int ticks_ = 0;
  bool Start(Request request, const Id& child = {}, const llm::SubagentRequest* sub = nullptr);
  void Finish(const Id& id, const llm::RunFinal& final);
  void Spawn(const llm::SubagentRequest& sub);
  void CollectAttachments(Request& request);
  void Approve(const llm::ApprovalRequest& request);
  void Ask(const llm::QuestionRequest& request);
  S Fingerprint(const Request& request) const;
};
}  // namespace desktop
