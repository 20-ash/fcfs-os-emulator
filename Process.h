#pragma once

#include <iostream>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <vector>
#include <string>
#include <fstream>
#include <atomic>
#include <iomanip>
#include <map>
#include <queue>
#include <memory>
#include <chrono>
#include <sstream>
#include <ctime>
#include <random>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <unordered_map>

// timestamp used by Process and the print records, ex: 08/06/2024 09:15:22AM
inline std::string getTimestamp()
{
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t); // windows
#else
    localtime_r(&t, &tm); // linux/mac
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm, "%m/%d/%Y %I:%M:%S%p");
    return oss.str();
}

enum class Instruction // defined the valid opcodes
{
    PRINT,
    DECLARE,
    ADD,
    SUBTRACT,
    SLEEP,
    FOR,
    READ,
    WRITE
};

// Instruction parameters and attributes
struct Attributes // represents a single instruction line
{
    Instruction type; // what opcode to execute
    std::string var1; // an instruction line can accept 3 args depending on type
    std::string var2;
    std::string var3;
    uint16_t value = 0;
    std::vector<Attributes> loopedTasks; // for FOR instruction
};

// Page-table metadata for demand paging.
struct PageTableEntry
{
    int frameNumber = -1;
    bool isValid = false;
    bool isDirty = false;
};

// Process struct (name, submit time, total commands, remaining commands, assigned core, finished flag)
struct Process // PCB
{
    std::string id;
    std::string submitTime;

    // NOTE: atomic<> indivisible reads and writes without needing a full mutex lock
    uint64_t totalCommands = 0;
    std::atomic<uint64_t> remainingCommands{0}; // how many top level commands are left
    std::atomic<int> assignedCore{-1};
    std::atomic<bool> isFinished{false};
    std::atomic<bool> isSleeping{false};
    std::atomic<uint8_t> sleepTicksRemaining{0};

    // symbol table
    std::unordered_map<std::string, uint16_t> variables;

    std::vector<Attributes> instructions;
    std::atomic<size_t> programCounter{0}; // Index of the next instruction in instructions to execute.

    // PRINT logs accessible through process-smi
    std::vector<std::string> logs;
    std::mutex logsMutex;

    std::atomic<bool> hasAccessViolation{false}; // if READ or WRITE hits invalid address, set to true
    std::string violationTime;                   // time a violation happened
    uint32_t violationAddress = 0;

    uint32_t memorySize = 16384; // modify to link to config
    std::unordered_map<uint32_t, PageTableEntry> pageTable;

    static constexpr size_t MAX_SYMBOL_TABLE_VARS = 32; // 2 bytes per uint16_t

    Process(std::string pid, std::vector<Attributes> instructionsList = {}, uint32_t memSize = 16384)
        : id(pid), instructions(std::move(instructionsList)), memorySize(memSize)
    {
        submitTime = getTimestamp(); // record submission time

        totalCommands = instructions.size(); // set total commands
        remainingCommands = totalCommands;   // set remaining commands
    }

    // Helper for parsing hex address string for READ and WRITE.
    bool parseHexAddress(const std::string &hexStr, uint32_t &outAddr)
    {
        if (hexStr.size() < 3 || (hexStr.substr(0, 2) != "0x" && hexStr.substr(0, 2) != "0X"))
            return false;
        try
        {
            size_t idx = 0;
            unsigned long val = std::stoul(hexStr, &idx, 16);
            if (idx != hexStr.size() || val > UINT32_MAX)
                return false;
            outAddr = static_cast<uint32_t>(val);
            return true;
        }
        catch (...)
        {
            return false;
        }
    }

    // Checker if address is inside dedicated memory space
    bool isValidAddress(uint32_t addr) const
    {
        return (static_cast<uint64_t>(addr) + sizeof(uint16_t)) <= memorySize;
    }

    // check if a value/arg is a valid uint16_t number and check if in symbol table
    uint16_t evaluateArgument(const std::string &arg)
    {
        // skips empty args
        if (arg.empty())
            return 0;

        // if arg is a number, return its value
        if (std::all_of(arg.begin(), arg.end(), [](unsigned char c)
                        { return std::isdigit(c); }))
        {
            unsigned long val = std::stoul(arg);
            return static_cast<uint16_t>(std::min(val, 65535UL));
        }

        auto it = variables.find(arg);
        if (it != variables.end())
            return it->second;

        if (variables.size() < MAX_SYMBOL_TABLE_VARS)
        {
            variables[arg] = 0;
        }
        return 0;
    }

    // clamp ALU or computed values [0, 65535]
    uint16_t clamp(long long val)
    {
        if (val < 0)
            return 0;
        if (val > 65535)
            return 65535;
        return static_cast<uint16_t>(val);
    }

    // Variable assigner to symbol table
    void setVariable(const std::string &varName, long long val)
    {
        if (varName.empty())
            return;

        // If variable doesn't exist yet and symbol table is full, ignore instruction
        if (variables.find(varName) == variables.end() &&
            variables.size() >= MAX_SYMBOL_TABLE_VARS)
        {
            return;
        }

        variables[varName] = clamp(val);
    }
};

// gen instructions for sample processes
inline std::vector<Attributes> generateSampleInstructions(int offset, uint64_t numInstruction)
{
    // randomized seed
    std::mt19937 rng(std::random_device{}() + offset);

    // random generation
    std::uniform_int_distribution<int> valDist(1, 100); // Value range
    std::uniform_int_distribution<int> sleepDist(1, 5); // Sleep ticks
    std::uniform_int_distribution<int> loopDist(2, 4);  // Loop repeats
    std::uniform_int_distribution<int> opDist(0, 6);    // 0..4 existing, 5 = READ, 6 = WRITE
    std::uniform_int_distribution<uint32_t> addrDist(0, (16384 / 2) - 1);

    auto getRandomHexAddr = [&]()
    {
        uint32_t addr = addrDist(rng) * 2;
        std::ostringstream oss;
        oss << "0x" << std::hex << std::uppercase << addr;
        return oss.str();
    };

    std::vector<std::string> varNames = {"x", "y", "z", "counter"};
    // pick from x, y, z, counter variable names
    auto getRandomVar = [&](std::mt19937 &gen)
    {
        std::uniform_int_distribution<size_t> varDist(0, varNames.size() - 1);
        return varNames[varDist(gen)];
    };

    std::vector<Attributes> instrs;
    uint64_t numInstructions = numInstruction; // # of instructions specified

    for (uint64_t i = 0; i < numInstructions; ++i) // generate n instructions and append to instrs
    {
        int opChoice = opDist(rng);

        switch (opChoice)
        {
        case 0: // DECLARE
            instrs.push_back({Instruction::DECLARE, getRandomVar(rng), std::to_string(valDist(rng))});
            break;

        case 1: // ADD
            instrs.push_back({Instruction::ADD, getRandomVar(rng), getRandomVar(rng), std::to_string(valDist(rng))});
            break;

        case 2: // SUBTRACT
            instrs.push_back({Instruction::SUBTRACT, getRandomVar(rng), getRandomVar(rng), std::to_string(valDist(rng))});
            break;

        case 3:                        // PRINT
            if (valDist(rng) % 2 == 0) // 50/50 chance of default or "value of"
            {
                instrs.push_back({Instruction::PRINT, "Value of " + getRandomVar(rng) + ": ", getRandomVar(rng)});
            }
            else
            {
                instrs.push_back({Instruction::PRINT, "", ""}); // Default "Hello world from <pid>!"
            }
            break;

        case 4: // SLEEP
            instrs.push_back({Instruction::SLEEP, std::to_string(sleepDist(rng))});
            break;
        case 5: // READ <var> <hex_addr>
            instrs.push_back({Instruction::READ, getRandomVar(rng), getRandomHexAddr()});
            break;

        case 6: // WRITE <hex_addr> <val_or_var>
            if (valDist(rng) % 2 == 0)
                instrs.push_back({Instruction::WRITE, getRandomHexAddr(), std::to_string(valDist(rng))});
            else
                instrs.push_back({Instruction::WRITE, getRandomHexAddr(), getRandomVar(rng)});
            break;
        }
    }
    // ]randomized nested FOR loop (2 levels here, capped at 3)
    Attributes innerPrint{Instruction::PRINT, "", ""};
    Attributes innerLoop{Instruction::FOR, "", "", "", static_cast<uint16_t>(loopDist(rng)), {innerPrint}};
    Attributes outerLoop{Instruction::FOR, "", "", "", static_cast<uint16_t>(loopDist(rng)), {innerLoop}};

    instrs.push_back(outerLoop);

    return instrs;
}

inline std::string trimWhitespace(const std::string &s)
{
    size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos)
        return "";
    size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

inline bool parseSingleInstruction(const std::string &rawStmt, Attributes &outAttr)
{
    std::string stmt = trimWhitespace(rawStmt);
    if (stmt.empty())
        return false;

    // for print instr
    if (stmt.rfind("PRINT", 0) == 0 && (stmt.size() == 5 || stmt[5] == '(' || std::isspace(static_cast<unsigned char>(stmt[5]))))
    {
        size_t openParen = stmt.find('(');
        size_t closeParen = stmt.rfind(')');
        if (openParen == std::string::npos || closeParen == std::string::npos || closeParen < openParen)
            return false;

        std::string inner = trimWhitespace(stmt.substr(openParen + 1, closeParen - openParen - 1));
        if (inner.empty())
        {
            outAttr = {Instruction::PRINT, "", ""};
            return true;
        }

        if (inner.front() != '"')
            return false;

        size_t endQuote = inner.find('"', 1);
        if (endQuote == std::string::npos)
            return false;

        std::string msg = inner.substr(1, endQuote - 1);
        std::string rest = trimWhitespace(inner.substr(endQuote + 1));

        if (rest.empty())
        {
            outAttr = {Instruction::PRINT, msg, ""};
            return true;
        }

        if (rest.front() != '+')
            return false;

        std::string varName = trimWhitespace(rest.substr(1));
        if (varName.empty())
            return false;

        outAttr = {Instruction::PRINT, msg, varName};
        return true;
    }

    // tokenize based on instr
    std::istringstream iss(stmt);
    std::vector<std::string> tokens;
    std::string tok;
    while (iss >> tok)
    {
        tokens.push_back(tok);
    }

    if (tokens.empty())
        return false;

    const std::string &op = tokens[0];
    if (op == "DECLARE" && tokens.size() == 3)
    {
        outAttr = {Instruction::DECLARE, tokens[1], tokens[2]};
        return true;
    }
    if (op == "ADD" && tokens.size() == 4)
    {
        outAttr = {Instruction::ADD, tokens[1], tokens[2], tokens[3]};
        return true;
    }
    if (op == "SUBTRACT" && tokens.size() == 4)
    {
        outAttr = {Instruction::SUBTRACT, tokens[1], tokens[2], tokens[3]};
        return true;
    }
    if (op == "READ" && tokens.size() == 3)
    {
        outAttr = {Instruction::READ, tokens[1], tokens[2]};
        return true;
    }
    if (op == "WRITE" && tokens.size() == 3)
    {
        outAttr = {Instruction::WRITE, tokens[1], tokens[2]};
        return true;
    }
    if (op == "SLEEP" && tokens.size() == 2)
    {
        outAttr = {Instruction::SLEEP, tokens[1]};
        return true;
    }

    return false;
}

inline bool parseUserInstructions(const std::string &rawBlock, std::vector<Attributes> &outInstrs)
{
    outInstrs.clear();

    std::string cleaned;
    cleaned.reserve(rawBlock.size());
    for (size_t i = 0; i < rawBlock.size(); ++i)
    {
        if (rawBlock[i] == '\\' && i + 1 < rawBlock.size() && rawBlock[i + 1] == '"')
        {
            cleaned.push_back('"');
            ++i;
        }
        else
        {
            cleaned.push_back(rawBlock[i]);
        }
    }

    std::vector<std::string> statements;
    std::string current;
    bool inQuotes = false;

    for (char c : cleaned)
    {
        if (c == '"')
        {
            inQuotes = !inQuotes;
            current.push_back(c);
        }
        else if (c == ';' && !inQuotes)
        {
            std::string trimmed = trimWhitespace(current);
            if (!trimmed.empty())
                statements.push_back(trimmed);
            current.clear();
        }
        else
        {
            current.push_back(c);
        }
    }
    std::string lastTrimmed = trimWhitespace(current);
    if (!lastTrimmed.empty())
        statements.push_back(lastTrimmed);

    // 1-50 instructions only
    if (statements.empty() || statements.size() > 50)
        return false;

    for (const auto &stmt : statements)
    {
        Attributes attr;
        if (!parseSingleInstruction(stmt, attr))
        {
            outInstrs.clear();
            return false;
        }
        outInstrs.push_back(std::move(attr));
    }

    return true;
}