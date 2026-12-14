#pragma once

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace orgness::win {
using Args = std::vector<std::string>;
using Env = std::vector<std::pair<std::string,std::string>>;
using Clock = std::chrono::steady_clock;
struct Command {
  Args argv;
  std::filesystem::path cwd, stdin_file;
  std::string input;
  Env environment;
  Clock::time_point deadline=Clock::time_point::max();
  std::function<bool()> stop;
  std::function<void(std::string_view)> progress;
  std::function<void(int)> started;
  size_t output_limit=65536, error_limit=65536;
  bool merge=false, shell=true;
};
void RunAsync(std::function<void()> work);
struct Response {
  int code=-1;
  bool cancelled=false,timeout=false,failed=false,out_cut=false,err_cut=false;
  std::string out,err;
};
Response Execute(const Command& command);
std::filesystem::path TemporaryFolder();

class Stdio {
 public:
  virtual ~Stdio()=default;
  virtual bool Transfer(const std::string& line,std::string* response,
                        const std::function<bool()>& stop,std::string* error)=0;
};
std::shared_ptr<Stdio> OpenStdio(std::string command,int timeout);
} // namespace orgness::win
