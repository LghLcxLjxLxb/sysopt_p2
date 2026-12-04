#include "xobo/Utils/CommandPattern.hpp"

#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <stdexcept>

namespace xobo {

class SystemCommand : public Command {
   public:
    explicit SystemCommand(std::string cmd) : cmd_(std::move(cmd)) {}

    int execute() const override;
    std::string description() const override;

   private:
    std::string cmd_;
};

class ExecvpCommand : public Command {
   public:
    explicit ExecvpCommand(std::vector<std::string> args) : args_(std::move(args)) {}

    int execute() const override;
    std::string description() const override;

   private:
    std::vector<std::string> args_;
};

int SystemCommand::execute() const { return std::system(cmd_.c_str()); }

std::string SystemCommand::description() const { return "System: " + cmd_; }

int ExecvpCommand::execute() const {
    std::vector<std::unique_ptr<char[]>> argvSmart;
    std::vector<char *> argv;
    for (const auto &arg : args_) {
        auto copy = std::make_unique<char[]>(arg.size() + 1);
        std::strcpy(copy.get(), arg.c_str());
        argvSmart.push_back(std::move(copy));
        argv.push_back(argvSmart.back().get());
    }
    argv.push_back(nullptr);
    return ::execvp(argv[0], argv.data());
}

std::string ExecvpCommand::description() const { return "Execvp: " + args_.front(); }

std::unique_ptr<Command> Command::create_system_command(std::string cmd) {
    return std::make_unique<SystemCommand>(std::move(cmd));
}

std::unique_ptr<Command> Command::create_execvp_command(std::vector<std::string> args) {
    return std::make_unique<ExecvpCommand>(std::move(args));
}

std::unique_ptr<FILE, Command::FileDeleter> Command::open_command_pipe(std::string cmd) {
    std::unique_ptr<FILE, Command::FileDeleter> pipe(popen(cmd.c_str(), "r"));
    if (!pipe) {
        throw std::runtime_error("Failed to open pipe for command: " + cmd);
    }
    return pipe;
}

}  // namespace xobo