#include "llm/sse.hpp"

#include <utility>

namespace orgness::llm {

SseParser::SseParser(Callback on_event) : on_event_(std::move(on_event)) {}

void SseParser::Feed(std::string_view chunk) {
  size_t i = 0;
  if (pending_cr_) {
    pending_cr_ = false;
    if (!chunk.empty() && chunk[0] == '\n') {
      i = 1;
    }
  }
  size_t seg_start = i;
  while (i < chunk.size()) {
    const char c = chunk[i];
    if (c == '\r' || c == '\n') {
      line_buf_.append(chunk.substr(seg_start, i - seg_start));
      ProcessLine(line_buf_);
      line_buf_.clear();
      if (c == '\r') {
        if (i + 1 < chunk.size()) {
          if (chunk[i + 1] == '\n') {
            ++i;
          }
        } else {
          pending_cr_ = true;
        }
      }
      seg_start = i + 1;
    }
    ++i;
  }
  if (seg_start < chunk.size()) {
    line_buf_.append(chunk.substr(seg_start));
  }
}

void SseParser::Finish() {
  pending_cr_ = false;
  if (!line_buf_.empty()) {
    ProcessLine(line_buf_);
    line_buf_.clear();
  }
  Dispatch();
}

void SseParser::ProcessLine(std::string_view line) {
  if (line.empty()) {
    Dispatch();
    return;
  }
  if (line.front() == ':') {
    return;  // SSE comment / keepalive.
  }
  std::string_view field = line;
  std::string_view value;
  if (const size_t colon = line.find(':'); colon != std::string_view::npos) {
    field = line.substr(0, colon);
    value = line.substr(colon + 1);
    if (!value.empty() && value.front() == ' ') {
      value.remove_prefix(1);
    }
  }
  if (field == "event") {
    event_name_.assign(value);
  } else if (field == "data") {
    if (has_data_) {
      data_buf_.push_back('\n');
    }
    data_buf_.append(value);
    has_data_ = true;
  }
}

void SseParser::Dispatch() {
  if (!has_data_) {
    event_name_.clear();
    return;
  }
  if (on_event_) {
    on_event_(event_name_, data_buf_);
  }
  event_name_.clear();
  data_buf_.clear();
  has_data_ = false;
}

}  // namespace orgness::llm
