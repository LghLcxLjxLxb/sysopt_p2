#pragma once
#include <memory>
#include <string>
#include <vector>

namespace xobo {

class Command {
   public:
    struct FileDeleter {
        void operator()(FILE *fp) const {
            if (fp) pclose(fp);
        }
    };

    virtual ~Command() = default;
    virtual int execute() const = 0;
    virtual std::string description() const = 0;

    static std::unique_ptr<Command> create_system_command(std::string cmd);
    static std::unique_ptr<Command> create_execvp_command(std::vector<std::string> args);

    static std::unique_ptr<FILE, FileDeleter> open_command_pipe(std::string cmd);
};

}  // namespace xobo
