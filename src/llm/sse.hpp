#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace orgness::llm {

class SseParser {
 public:
  using Callback =
      std::function<void(std::string_view event, std::string_view data)>;

  explicit SseParser(Callback on_event);

  void Feed(std::string_view chunk);
  void Finish();

 private:
  void ProcessLine(std::string_view line);
  void Dispatch();

  Callback on_event_;
  std::string line_buf_;
  std::string event_name_;
  std::string data_buf_;
  bool has_data_ = false;
  bool pending_cr_ = false;
};

}  // namespace orgness::llm
