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
#include <algorithm>
#include <unordered_map>
#include <cstdint>
#include <limits>
#include <random>
#include <cctype>
#include "Process.h"
#include "Config.h"
#include "MemoryManager.h"

MemoryManager memoryManager; // Shared memory manager instance

std::queue<std::shared_ptr<Process>> readyQueue; // FCFS
std::mutex queueMutex;

std::vector<std::shared_ptr<Process>> runningList; // processes on a core right now
std::mutex runningMutex;

std::vector<std::shared_ptr<Process>> finishedList; // processes that are done
std::mutex finishedMutex;

std::vector<std::shared_ptr<Process>> sleepingList;
std::mutex sleepingMutex;

std::condition_variable queueCV;                   // wakes up the workers; will be used when exiting
std::map<std::string, std::ofstream> processFiles; // one file per process
std::mutex fileMutex;

std::map<std::string, std::shared_ptr<Process>> allProcesses; // MODIFIED
std::mutex allProcessesMutex;

std::atomic<bool> emulatorRunning{true}; // set to false on exit

// Core assignments state to manage exactly 4 worker threads
std::vector<std::shared_ptr<Process>> coreAssignments;
std::mutex coreMutex;

const std::string PROMPT = "root:\\> ";

Config config;

std::atomic<bool> initialized{false};
std::atomic<bool> generatingProcesses{false};
std::atomic<uint64_t> cpuCycles{0};
std::atomic<uint64_t> frameCounter{0};
std::atomic<int> processCounter{0};
std::atomic<uint64_t> nextProcessTick{0};

// Aggregate CPU accounting. Ticks are counted per configured CPU core.
std::atomic<uint64_t> cpuIdleTicks{0};
std::atomic<uint64_t> cpuActiveTicks{0};
std::atomic<uint64_t> cpuTotalTicks{0};

// Memory-manager integration points. The memory-management work owned by the
// other contributors can replace these stub values without changing either
// command's output or command handling.
struct MemoryStats
{
    uint64_t totalBytes = 0;
    uint64_t usedBytes = 0;
    uint64_t freeBytes = 0;
    uint64_t activeBytes = 0;
    uint64_t inactiveBytes = 0;
    uint64_t pagesPagedIn = 0;
    uint64_t pagesPagedOut = 0;
};

MemoryStats getMemoryStats()
{
    auto stats = memoryManager.getStats();

    return {
        stats.totalBytes,
        stats.usedBytes,
        stats.freeBytes,
        stats.activeBytes,
        stats.inactiveBytes,
        stats.pagesPagedIn,
        stats.pagesPagedOut
    };
}

uint64_t getProcessMemoryBytes(const Process &process)
{
    return memoryManager.getProcessResidentBytes(process);
}

std::string formatMiB(uint64_t bytes)
{
    std::ostringstream out;
    out << std::fixed << std::setprecision(2)
        << (static_cast<double>(bytes) / (1024.0 * 1024.0));
    return out.str();
}

std::vector<std::thread> workers;
std::thread schedulerThreadHandle;
std::thread cpuTickThreadHandle;

void writePrintRecord(std::shared_ptr<Process> process, int core, const std::string &msg)
{
    std::string line = "(" + getTimestamp() + ") Core:" + std::to_string(core) + " \"" + msg + "\"";

    {
        std::lock_guard<std::mutex> lock(process->logsMutex);
        process->logs.push_back(line);
    }

    std::lock_guard<std::mutex> lock(fileMutex);

    auto it = processFiles.find(process->id);

    if (it == processFiles.end())
    {
        std::ofstream f(process->id + "_output.txt", std::ios::out | std::ios::trunc);

        if (!f.is_open())
            return;

        f << "Process name: " << process->id << "\nLogs:\n\n";
        it = processFiles.emplace(process->id, std::move(f)).first;
    }

    it->second << line << "\n"
               << std::flush;
}

// declaration for executeInstructionList
bool executeInstruction(std::shared_ptr<Process> process, int coreId, const Attributes &instruction, int depth);

// runs a list of instructions sequentially for FOR
bool executeInstructionList(std::shared_ptr<Process> proc, int coreId, const std::vector<Attributes> &list, int depth)
{
    for (const auto &instr : list)
    {
        if (!executeInstruction(proc, coreId, instr, depth))
        {
            return false;
        }
    }
    return true;
}

bool executeInstruction(std::shared_ptr<Process> process, int coreId, const Attributes &instruction, int depth)
{
    // Wait for the next CPU clock tick
    uint64_t startTick = frameCounter.load();
    while (frameCounter.load() == startTick && emulatorRunning)
    {
        std::this_thread::yield();
    }

    switch (instruction.type)
    {
    case Instruction::PRINT:
    {
        std::string outputString = instruction.var1;

        if (!instruction.var2.empty())
        {
            uint16_t val = process->evaluateArgument(instruction.var2);
            outputString += std::to_string(val);
        }

        if (outputString.empty())
        {
            outputString = "Hello World from " + process->id + "!";
        }

        writePrintRecord(process, coreId, outputString);
        break;
    }

    case Instruction::DECLARE:
    {
        process->setVariable(instruction.var1, process->evaluateArgument(instruction.var2));
        break;
    }

    case Instruction::ADD:
    {
        uint16_t op1 = process->evaluateArgument(instruction.var2);
        uint16_t op2 = process->evaluateArgument(instruction.var3);
        process->setVariable(instruction.var1, op1 + op2);
        break;
    }

    case Instruction::SUBTRACT:
    {
        uint16_t op1 = process->evaluateArgument(instruction.var2);
        uint16_t op2 = process->evaluateArgument(instruction.var3);
        process->setVariable(instruction.var1, op1 - op2);
        break;
    }

    case Instruction::SLEEP:
    {
        process->sleepTicksRemaining = static_cast<uint8_t>(
            process->evaluateArgument(instruction.var1));

        process->isSleeping = true;
        process->remainingCommands--;
        return false;
    }

    case Instruction::FOR:
    {
        if (depth >= 3)
        {
            break;
        }

        for (uint16_t i = 0; i < instruction.value; ++i)
        {
            if (!executeInstructionList(process, coreId, instruction.loopedTasks, depth + 1))
            {
                return false;
            }
        }
        break;
    }

    case Instruction::READ:
    {
        uint32_t addr = 0;

        if (!process->parseHexAddress(instruction.var2, addr) ||
            !process->isValidAddress(addr))
        {
            process->hasAccessViolation = true;
            process->violationTime = getTimestamp();
            process->violationAddress = addr;
            process->isFinished = true;
            return false;
        }

        uint16_t val = 0;

        if (!memoryManager.readWord(process, addr, val))
        {
            process->hasAccessViolation = true;
            process->violationTime = getTimestamp();
            process->violationAddress = addr;
            process->isFinished = true;
            return false;
        }

        process->setVariable(instruction.var1, val);
        break;
    }

    case Instruction::WRITE:
    {
        uint32_t addr = 0;

        if (!process->parseHexAddress(instruction.var1, addr) ||
            !process->isValidAddress(addr))
        {
            process->hasAccessViolation = true;
            process->violationTime = getTimestamp();
            process->violationAddress = addr;
            process->isFinished = true;
            return false;
        }

        uint16_t val = process->evaluateArgument(instruction.var2);

        if (!memoryManager.writeWord(process, addr, val))
        {
            process->hasAccessViolation = true;
            process->violationTime = getTimestamp();
            process->violationAddress = addr;
            process->isFinished = true;
            return false;
        }

        break;
    }
    } // IMPORTANT: closes the switch statement

    process->remainingCommands--;
    return true;
}

void cpuTickThread()
{
    while (emulatorRunning)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        uint64_t tick = ++cpuCycles;
        frameCounter = tick;

        // Count one CPU tick for each configured core on every scheduler tick.
        uint64_t busyCores = 0;
        {
            std::lock_guard<std::mutex> lock(coreMutex);
            for (const auto &core : coreAssignments)
                if (core != nullptr)
                    ++busyCores;
        }
        const uint64_t totalCores = coreAssignments.size();
        cpuTotalTicks.fetch_add(totalCores);
        cpuActiveTicks.fetch_add(busyCores);
        cpuIdleTicks.fetch_add(totalCores - busyCores);

        // scheduler-start batch generation: every config.batchProcessFreq ticks
        if (generatingProcesses && config.batchProcessFreq > 0 &&
            tick >= nextProcessTick)
        {
            nextProcessTick = tick + config.batchProcessFreq;
            ++processCounter;
            std::ostringstream name;
            name << "p" << std::setw(2) << std::setfill('0') << processCounter.load();

            std::mt19937 rng(std::random_device{}() + processCounter.load());
            std::uniform_int_distribution<uint64_t> insDist(config.minIns, config.maxIns);

            uint64_t numInstructions = insDist(rng);

            auto instrs = generateSampleInstructions(processCounter.load(), numInstructions);
            auto proc = std::make_shared<Process>(name.str(), instrs);
            memoryManager.registerProcess(proc);

            // Add to allProcesses map
            {
                std::lock_guard<std::mutex> lock(allProcessesMutex);
                allProcesses[proc->id] = proc;
            }

            // Add to ready queue
            {
                std::lock_guard<std::mutex> lock(queueMutex);
                readyQueue.push(proc);
            }

            queueCV.notify_all();
        }
    }
}

void workerThread(int coreId)
{
    // 1 thread per CPU worker
    while (emulatorRunning)
    {
        std::shared_ptr<Process> currentProc = nullptr;
        {
            std::unique_lock<std::mutex> lock(coreMutex);
            queueCV.wait(lock, [coreId]()
                         { return !emulatorRunning || coreAssignments[coreId] != nullptr; });

            if (!emulatorRunning && coreAssignments[coreId] == nullptr)
            {
                break;
            }

            currentProc = coreAssignments[coreId];
        }

        if (currentProc)
        {
            bool yielded = false;
            bool isSleep = false;
            uint64_t quantumUsed = 0;

            memoryManager.restoreContext(currentProc);

            while (currentProc->programCounter < currentProc->instructions.size())
            {
                const auto &instr = currentProc->instructions[currentProc->programCounter];
                bool continueExec = executeInstruction(currentProc, coreId, instr, 0);

                currentProc->programCounter++;
                ++quantumUsed;

                if (!continueExec) // SLEEP was executed
                {
                    yielded = true;
                    if (!currentProc->hasAccessViolation) // Only sleep if it wasnt a crash
                    {
                        isSleep = true;
                    }
                    break;
                }

                // RR: preempt if quantum exhausted
                if (config.scheduler == "rr" && quantumUsed >= config.quantumCycles)
                {
                    yielded = true;
                    break;
                }
            }

            bool reallyFinished = currentProc->hasAccessViolation ||
                      (currentProc->programCounter >= currentProc->instructions.size());

            // Save context if process is not finished
            if (!reallyFinished)
            {
                memoryManager.saveContext(currentProc);
            }

            if (reallyFinished)
            {
                currentProc->isFinished = true;
                currentProc->variables.clear();
                memoryManager.releaseProcess(currentProc);
            }

            // Remove process from runningList
            {
                std::lock_guard<std::mutex> lock(runningMutex);
                runningList.erase(
                    std::remove(runningList.begin(), runningList.end(), currentProc),
                    runningList.end());
            }

            if (isSleep)
            {
                std::lock_guard<std::mutex> lock(sleepingMutex);
                sleepingList.push_back(currentProc);
            }
            else if (reallyFinished)
            {
                std::lock_guard<std::mutex> lock(finishedMutex);
                finishedList.push_back(currentProc);
            }
            else
            {
                // RR quantum preemption: back to ready queue
                std::lock_guard<std::mutex> lock(queueMutex);
                readyQueue.push(currentProc);
                queueCV.notify_all();
            }

            // Free the process from its assigned core.
            // Reset assignedCore before marking the core as available so
            // process-smi/screen -ls cannot report a preempted or sleeping
            // process as still running on this core.
            {
                std::lock_guard<std::mutex> lock(coreMutex);
                currentProc->assignedCore = -1;
                coreAssignments[coreId] = nullptr;
            }
            queueCV.notify_all();
        }
    }
}

void schedulerThread()
{
    while (emulatorRunning)
    {
        // sleeping queue
        {
            std::lock_guard<std::mutex> sleepLock(sleepingMutex);
            for (auto it = sleepingList.begin(); it != sleepingList.end();)
            {
                auto &proc = *it;
                if (proc->sleepTicksRemaining > 0)
                {
                    proc->sleepTicksRemaining--;
                }

                if (proc->sleepTicksRemaining == 0)
                {
                    proc->isSleeping = false;
                    {
                        std::lock_guard<std::mutex> qLock(queueMutex);
                        readyQueue.push(proc);
                    }
                    it = sleepingList.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }

        std::shared_ptr<Process> currentProc = nullptr;
        int idleCore = -1;

        // check for a core and a process
        {
            // lock both mutexes
            std::lock(coreMutex, queueMutex);
            std::lock_guard<std::mutex> lockCore(coreMutex, std::adopt_lock);
            std::lock_guard<std::mutex> lockQueue(queueMutex, std::adopt_lock);

            // check if core i is available
            if (!readyQueue.empty())
            {
                for (int i = 0; i < static_cast<int>(coreAssignments.size()); ++i)
                {
                    if (coreAssignments[i] == nullptr)
                    {
                        idleCore = i;
                        break;
                    }
                }

                // FIFO - assign core to process
                if (idleCore != -1)
                {
                    currentProc = readyQueue.front();
                    readyQueue.pop();

                    currentProc->assignedCore = idleCore;
                    coreAssignments[idleCore] = currentProc;
                }
            }
        }

        // if process was assigned, add to runningList
        if (currentProc != nullptr)
        {
            {
                std::lock_guard<std::mutex> lock(runningMutex);
                runningList.push_back(currentProc);
            }

            // call other threads
            queueCV.notify_all();
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

// MODIFIED
std::string generateSystemReport()
{
    std::ostringstream oss;

    int coresUsed = 0;
    int coresTotal = 0;

    {
        std::lock_guard<std::mutex> lock(coreMutex);

        coresTotal = static_cast<int>(coreAssignments.size());

        for (auto &core : coreAssignments)
        {
            if (core != nullptr)
                coresUsed++;
        }
    }

    int utilization = (coresTotal > 0)
                          ? (coresUsed * 100 / coresTotal)
                          : 0;

    oss << "CPU utilization: " << utilization << "%\n";
    oss << "Cores used: " << coresUsed << "\n";
    oss << "Cores available: " << coresTotal - coresUsed << "\n";
    oss << "----------------------------------------\n";

    oss << "Running processes:\n";

    {
        std::lock_guard<std::mutex> lock(allProcessesMutex);
        for (auto &entry : allProcesses)
        {
            auto &p = entry.second;
            if (!p->isFinished)
            {
                std::string status;
                if (p->isSleeping)
                    status = "Sleeping";
                else if (p->assignedCore.load() >= 0)
                    status = "Core: " + std::to_string(p->assignedCore.load());
                else
                    status = "Waiting";

                oss << std::left << std::setw(10) << p->id
                    << "(" << p->submitTime << ")   "
                    << std::setw(12) << status
                    << p->programCounter.load()
                    << " / " << p->instructions.size() << "\n";
            }
        }
    }

    oss << "\nFinished processes:\n";

    {
        std::lock_guard<std::mutex> lock(allProcessesMutex);
        for (auto &entry : allProcesses)
        {
            auto &p = entry.second;
            if (p->isFinished)
            {
                oss << std::left << std::setw(10) << p->id
                    << "(" << p->submitTime << ")   "
                    << std::setw(12) << "Finished"
                    << p->instructions.size()
                    << " / " << p->instructions.size() << "\n";
            }
        }
    }

    oss << "----------------------------------------\n";
    return oss.str();
}

void cmdProcessSmi()
{
    const MemoryStats memory = getMemoryStats();

    uint64_t busyCores = 0;
    uint64_t totalCores = 0;
    {
        std::lock_guard<std::mutex> lock(coreMutex);
        totalCores = coreAssignments.size();
        for (const auto &core : coreAssignments)
            if (core != nullptr)
                ++busyCores;
    }

    const double cpuUtilization = totalCores == 0
        ? 0.0
        : (100.0 * static_cast<double>(busyCores) / totalCores);
    const double memoryUtilization = memory.totalBytes == 0
        ? 0.0
        : (100.0 * static_cast<double>(memory.usedBytes) / memory.totalBytes);

    std::cout << "\n+------------------------------------------------------+\n";
    std::cout << "|                 CSOPESY PROCESS-SMI                  |\n";
    std::cout << "+------------------------------------------------------+\n";
    std::cout << "CPU Utilization:       " << std::fixed << std::setprecision(2)
              << cpuUtilization << "% (" << busyCores << "/" << totalCores
              << " cores)\n";
    std::cout << "Memory Usage:          " << formatMiB(memory.usedBytes)
              << " MiB / " << formatMiB(memory.totalBytes) << " MiB\n";
    std::cout << "Memory Utilization:    " << std::fixed << std::setprecision(2)
              << memoryUtilization << "%\n";
    std::cout << "Memory Available:      " << formatMiB(memory.freeBytes) << " MiB\n";
    std::cout << "+------------------------------------------------------+\n";
    std::cout << "Running processes and memory usage:\n";
    std::cout << std::left << std::setw(22) << "Process name"
              << std::right << std::setw(14) << "Memory (MiB)"
              << "   Status\n";
    std::cout << "--------------------------------------------------------\n";

    bool foundProcess = false;
    {
        std::lock_guard<std::mutex> lock(allProcessesMutex);
        for (const auto &entry : allProcesses)
        {
            const auto &process = entry.second;
            if (process->isFinished.load())
                continue;

            foundProcess = true;
            std::string status;
            if (process->isSleeping.load())
                status = "Sleeping";
            else if (process->assignedCore.load() >= 0)
                status = "Running (Core " + std::to_string(process->assignedCore.load()) + ")";
            else
                status = "Ready";

            std::cout << std::left << std::setw(22) << process->id
                      << std::right << std::setw(14)
                      << formatMiB(getProcessMemoryBytes(*process))
                      << "   " << status << "\n";
        }
    }

    if (!foundProcess)
        std::cout << "No active processes.\n";

    std::cout << "+------------------------------------------------------+\n";
}

void cmdVmstat()
{
    const MemoryStats memory = getMemoryStats();
    const uint64_t totalTicks = cpuTotalTicks.load();
    const uint64_t activeTicks = cpuActiveTicks.load();
    const uint64_t idleTicks = cpuIdleTicks.load();

    uint64_t activeProcesses = 0;
    uint64_t inactiveProcesses = 0;
    uint64_t sleepingProcesses = 0;
    {
        std::lock_guard<std::mutex> lock(allProcessesMutex);
        for (const auto &entry : allProcesses)
        {
            const auto &process = entry.second;
            if (process->isFinished.load())
                ++inactiveProcesses;
            else
            {
                ++activeProcesses;
                if (process->isSleeping.load())
                    ++sleepingProcesses;
            }
        }
    }

    std::cout << "\n---------------------- VMSTAT -------------------------\n";
    std::cout << std::left << std::setw(28) << "Active processes" << activeProcesses << "\n";
    std::cout << std::left << std::setw(28) << "Inactive processes" << inactiveProcesses << "\n";
    std::cout << std::left << std::setw(28) << "Sleeping processes" << sleepingProcesses << "\n";
    std::cout << "--------------------------------------------------------\n";
    std::cout << std::left << std::setw(28) << "Total memory (bytes)" << memory.totalBytes << "\n";
    std::cout << std::left << std::setw(28) << "Used memory (bytes)" << memory.usedBytes << "\n";
    std::cout << std::left << std::setw(28) << "Free memory (bytes)" << memory.freeBytes << "\n";
    std::cout << std::left << std::setw(28) << "Active memory (bytes)" << memory.activeBytes << "\n";
    std::cout << std::left << std::setw(28) << "Inactive memory (bytes)" << memory.inactiveBytes << "\n";
    std::cout << "--------------------------------------------------------\n";
    std::cout << std::left << std::setw(28) << "Idle CPU ticks" << idleTicks << "\n";
    std::cout << std::left << std::setw(28) << "Active CPU ticks" << activeTicks << "\n";
    std::cout << std::left << std::setw(28) << "Total CPU ticks" << totalTicks << "\n";
    std::cout << "--------------------------------------------------------\n";
    std::cout << std::left << std::setw(28) << "Num paged in" << memory.pagesPagedIn << "\n";
    std::cout << std::left << std::setw(28) << "Num paged out" << memory.pagesPagedOut << "\n";
    std::cout << "--------------------------------------------------------\n";
}

void cmdScreenLs()
{
    std::cout << generateSystemReport() << PROMPT;
}

void cmdReportUtil()
{
    std::string report = generateSystemReport();
    std::ofstream outFile("csopesy-log.txt", std::ios::out | std::ios::trunc);

    if (outFile.is_open())
    {
        outFile << report;
        outFile.close();
        std::cout << "Report generated at csopesy-log.txt!\n> " << PROMPT;
    }
    else
    {
        std::cout << "Failed to generate report file.\n> " << PROMPT;
    }
}

// "Type "exit" to close your emulator."
void shutdownEmulator()
{
    std::cout << "\nShutting down...\n";
    emulatorRunning = false;
    queueCV.notify_all(); // wake up sleeping workers to stop for shutting down
}

// Attach to a process screen for viewing logs and process-smi
void attachProcessScreen(std::shared_ptr<Process> process)
{
    std::string command;

    std::cout << "\nAttached to process: " << process->id << "\n";
    std::cout << "Enter 'process-smi' to view process information or 'exit' to return.\n";

    while (emulatorRunning)
    {
        std::cout << process->id << "> ";

        if (!std::getline(std::cin, command))
            return;

        if (command == "exit")
        {
            std::cout << "Detached from " << process->id << ".\n";
            return;
        }
        else if (command == "process-smi")
        {
            // Display process information
            std::cout << "\nProcess name: " << process->id << "\n";
            std::cout << "Current instruction line: "
                      << std::min(process->programCounter.load(),
                                  process->instructions.size())
                      << "\n";
            std::cout << "Total lines of code: "
                      << process->instructions.size() << "\n\n";
        }
        else
        {
            std::cout << "Invalid command. Available commands: process-smi | exit\n";
        }
    }

    if (process->isFinished)
        std::cout << "\nFinished!\n";
}

int main()
{
    std::cout << "Welcome to CSOPESY Emulator!\n";
    std::cout << "Developers:\n Bactong, Gabrielle Joei V.\n Lee, Ashley Fiona S. \n Lobo, Shirley Marie A. \n Roldan, Beatrice C.";
    std::cout << "Last updated: 11-02-2026\n\n";

    std::cout << "> ";
    std::string input;
    while (emulatorRunning && std::getline(std::cin, input))
    {
        if (!initialized && input != "initialize" && input != "exit")
        {
            std::cout << "Please run 'initialize' first.\n> ";
        }
        else if (input == "initialize")
        {
            std::string err;
            if (!loadConfig("config.txt", config, err))
            {
                std::cout << "Config error: " << err << "\n> ";
            }
            else
            {
                // Initialize memory manager
               if (!memoryManager.initialize(config.maxOverallMem, config.memPerFrame))
                {
                    std::cout << "Failed to initialize memory manager.\n> ";
                    continue;
                }
                if (workers.empty())
                {
                    coreAssignments.assign(config.numCpu, nullptr);
                    for (uint64_t i = 0; i < config.numCpu; ++i)
                        workers.emplace_back(workerThread, static_cast<int>(i));

                    schedulerThreadHandle = std::thread(schedulerThread);
                    cpuTickThreadHandle = std::thread(cpuTickThread);
                }

                initialized = true;
                std::cout << "Initialized with " << config.numCpu << " cores.\n> ";
            }
        }
        else if (input == "scheduler-start")
        {
            if (!initialized)
            {
                std::cout << "Please run 'initialize' first.\n> ";
            }
            else
            {
                generatingProcesses = true;
                nextProcessTick = cpuCycles.load() + config.batchProcessFreq;
                std::cout << "Scheduler started.\n> ";
            }
        }
        else if (input == "scheduler-stop")
        {
            generatingProcesses = false;
            std::cout << "Scheduler stopped.\n> ";
        }
        else if (input == "process-smi")
        {
            cmdProcessSmi();
            std::cout << PROMPT;
        }
        else if (input == "vmstat")
        {
            cmdVmstat();
            std::cout << PROMPT;
        }
        else if (input == "screen -ls")
        {
            cmdScreenLs();
        }
        else if (input == "report-util")
        {
            cmdReportUtil();
        }
        else if (input.rfind("screen -s ", 0) == 0)
        {
            std::string pname = input.substr(10);

            if (pname.empty())
            {
                std::cout << "Usage: screen -s <process name>\n> ";
            }
            else
            {
                bool exists = false;

                // Check if the process name is already taken
                {
                    std::lock_guard<std::mutex> lock(allProcessesMutex);
                    exists = (allProcesses.find(pname) != allProcesses.end());
                }

                if (exists)
                {
                    std::cout << "Process " << pname << " already exists.\n> ";
                }
                else
                {
                    // Generate the number of instructions using config.txt
                    int processNumber = ++processCounter;

                    std::mt19937 rng(std::random_device{}() + processNumber);
                    std::uniform_int_distribution<uint64_t> insDist(
                        config.minIns, config.maxIns);

                    uint64_t numInstructions = insDist(rng);

                    // Create the process using the name entered by the user
                    auto instrs = generateSampleInstructions(processNumber, numInstructions);
                    auto process = std::make_shared<Process>(pname, instrs);
                    memoryManager.registerProcess(process);

                    // Store the process in allProcesses
                    {
                        std::lock_guard<std::mutex> lock(allProcessesMutex);
                        allProcesses[pname] = process;
                    }

                    // Add the process to the ready queue
                    {
                        std::lock_guard<std::mutex> lock(queueMutex);
                        readyQueue.push(process);
                    }

                    queueCV.notify_all();

                    std::cout << "Process " << pname << " created successfully.\n";

                    // Open the newly created process screen
                    attachProcessScreen(process);
                }
            }
        }
        else if (input.rfind("screen -r ", 0) == 0)
        {
            std::string pname = input.substr(10); // Extract process name after "screen -r "

            if (pname.empty())
            { // Check if process name is empty
                std::cout << "Usage: screen -r <process name>\n> ";
            }
            else
            {
                std::shared_ptr<Process> process = nullptr;

                { // Lock the allProcessesMutex to safely access the allProcesses map
                    std::lock_guard<std::mutex> lock(allProcessesMutex);

                    auto it = allProcesses.find(pname);

                    if (it != allProcesses.end())
                    {
                        process = it->second;
                    }
                }

                if (process != nullptr)
                {
                    attachProcessScreen(process);
                }
                else
                {
                    std::cout << "Process " << pname << " not found.\n> ";
                }
            }
        }
        else if (input.rfind("screen -c ", 0) == 0)
        {
            std::string rest = trimWhitespace(input.substr(10));

            // get user code from line input
            size_t firstQuote = rest.find('"');
            size_t lastQuote = rest.rfind('"');

            if (firstQuote == std::string::npos || lastQuote == firstQuote)
            {
                std::cout << "invalid command\n> ";
                continue;
            }

            if (!trimWhitespace(rest.substr(lastQuote + 1)).empty())
            {
                std::cout << "invalid command\n> ";
                continue;
            }

            std::string headerPart = trimWhitespace(rest.substr(0, firstQuote));
            std::string instrBlock = rest.substr(firstQuote + 1, lastQuote - firstQuote - 1);

            // parse header
            std::istringstream headerIss(headerPart);
            std::string pname, memStr, extra;
            headerIss >> pname;

            if (pname.empty())
            {
                std::cout << "invalid command\n> ";
                continue;
            }

            uint32_t memSize = 16384; // default mem size if omitted
            if (headerIss >> memStr)
            {
                if (headerIss >> extra) // invalid args
                {
                    std::cout << "invalid command\n> ";
                    continue;
                }
                // check if memStr is a + integer
                if (!std::all_of(memStr.begin(), memStr.end(), [](unsigned char c)
                                 { return std::isdigit(c); }))
                {
                    std::cout << "invalid command\n> ";
                    continue;
                }
                unsigned long parsedMem = std::stoul(memStr);
                if (parsedMem == 0 || parsedMem > UINT32_MAX)
                {
                    std::cout << "invalid command\n> ";
                    continue;
                }
                memSize = static_cast<uint32_t>(parsedMem);
            }

            // Parse and validate the instructions
            std::vector<Attributes> userInstrs;
            if (!parseUserInstructions(instrBlock, userInstrs))
            {
                std::cout << "invalid command\n> ";
                continue;
            }

            // ensure process name unique
            bool exists = false;
            {
                std::lock_guard<std::mutex> lock(allProcessesMutex);
                exists = (allProcesses.find(pname) != allProcesses.end());
            }

            if (exists)
            {
                std::cout << "Process " << pname << " already exists.\n> ";
                continue;
            }

            // create process, assign mem size, queue, attach screen
            auto process = std::make_shared<Process>(pname, std::move(userInstrs));
            process->memorySize = memSize;
            memoryManager.registerProcess(process);

            {
                std::lock_guard<std::mutex> lock(allProcessesMutex);
                allProcesses[pname] = process;
            }
            {
                std::lock_guard<std::mutex> lock(queueMutex);
                readyQueue.push(process);
            }

            queueCV.notify_all();
            std::cout << "Process " << pname << " created successfully.\n";
            attachProcessScreen(process);
        }
        else if (input == "exit")
        {
            shutdownEmulator();
            break;
        }
        else
        {
            std::cout << "Available commands: initialize | screen -s <name> | screen -r <name> | screen -ls | process-smi | vmstat | scheduler-start | scheduler-stop | report-util | exit\n> ";
        }
    }

    // wait for all threads to stop first
    emulatorRunning = false;
    queueCV.notify_all();

    if (cpuTickThreadHandle.joinable())
        cpuTickThreadHandle.join();

    for (auto &t : workers)
    {
        if (t.joinable())
            t.join();
    }

    if (schedulerThreadHandle.joinable())
        schedulerThreadHandle.join();

    // close the files only after the threads are done
    {
        std::lock_guard<std::mutex> lock(fileMutex);
        for (auto &f : processFiles)
            if (f.second.is_open())
                f.second.close();
        processFiles.clear();
    }

    std::cout << "Done.\n";
    return 0;
}