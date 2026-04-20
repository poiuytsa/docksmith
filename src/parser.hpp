#pragma once
#include <string>
#include <vector>

struct Instruction {
    int         line_num = 0;
    std::string op;   // upper-case: FROM COPY RUN WORKDIR ENV CMD
    std::string args; // everything after the op keyword
};

// Parses a Docksmithfile; throws std::runtime_error on unknown instruction.
std::vector<Instruction> parse_docksmithfile(const std::string& path);

// Individual instruction parsers — throw on malformed input.
void        parse_from   (const std::string& args, std::string& name, std::string& tag);
void        parse_env    (const std::string& args, std::string& key,  std::string& val);
std::vector<std::string> parse_cmd(const std::string& args);
void        parse_copy   (const std::string& args,
                          std::vector<std::string>& srcs, std::string& dest);
