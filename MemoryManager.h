#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>
#include <cstddef>
#include <utility>

#include "Process.h"

// Demand-paging memory manager.
// Physical memory is divided into fixed-size frames. Virtual pages are loaded
// only when an instruction references them. FIFO is used when all frames are occupied.
class MemoryManager
{
private:
    struct Frame
    {
        bool occupied = false;
        std::shared_ptr<Process> owner;
        size_t pageIndex = 0;
        std::unordered_map<uint32_t, uint16_t> words; // byte offset within this page -> uint16 value
    };

    mutable std::mutex mutex;
    std::vector<Frame> frames;
    std::deque<size_t> fifoFrames;
    uint64_t totalBytes = 0;
    uint64_t pageBytes = 256;
    uint64_t pagesPagedIn = 0;
    uint64_t pagesPagedOut = 0;
    std::string backingStorePath = "csopesy-backing-store.txt";

    void appendPageRecord(const Frame &frame)
    {
        std::ofstream out(backingStorePath, std::ios::app);
        if (!out)
            return;

        out << "PAGE " << std::quoted(frame.owner->id) << " "
            << frame.pageIndex << " " << frame.words.size() << "\n";
        for (const auto &entry : frame.words)
            out << entry.first << " " << entry.second << "\n";
        ++pagesPagedOut;
    }

    std::unordered_map<uint32_t, uint16_t> readPageRecord(
        const std::string &pid, size_t pageIndex)
    {
        std::unordered_map<uint32_t, uint16_t> latest;
        std::ifstream in(backingStorePath);
        if (!in)
            return latest;

        std::string line;
        while (std::getline(in, line))
        {
            std::istringstream header(line);
            std::string recordType, recordPid;
            size_t recordPage = 0;
            size_t count = 0;

            if (!(header >> recordType))
                continue;

            if (recordType == "PAGE")
            {
                if (!(header >> std::quoted(recordPid) >> recordPage >> count))
                    continue;

                std::unordered_map<uint32_t, uint16_t> contents;
                for (size_t i = 0; i < count; ++i)
                {
                    if (!std::getline(in, line))
                        break;
                    std::istringstream item(line);
                    uint32_t offset = 0;
                    uint16_t value = 0;
                    if (item >> offset >> value)
                        contents[offset] = value;
                }

                if (recordPid == pid && recordPage == pageIndex)
                    latest = std::move(contents);
            }
            else if (recordType == "CONTEXT")
            {
                // Context records are handled by restoreContext().
                continue;
            }
        }
        return latest;
    }

    void evictFrame(size_t frameIndex)
    {
        Frame &frame = frames[frameIndex];
        if (!frame.occupied || !frame.owner)
            return;

        appendPageRecord(frame);

        if (frame.pageIndex < frame.owner->pageTable.size())
        {
            auto &pte = frame.owner->pageTable[frame.pageIndex];
            pte.frameNumber = -1;
            pte.isValid = false;
            pte.isDirty = false;
        }

        frame = Frame{};
    }

    bool ensureResidentLocked(const std::shared_ptr<Process> &process, size_t pageIndex)
    {
        if (!process || pageIndex >= process->pageTable.size())
            return false;

        auto &pte = process->pageTable[pageIndex];
        if (pte.isValid && pte.frameNumber >= 0 &&
            static_cast<size_t>(pte.frameNumber) < frames.size())
            return true;

        size_t frameIndex = frames.size();

        // Prefer a free physical frame.
        for (size_t i = 0; i < frames.size(); ++i)
        {
            if (!frames[i].occupied)
            {
                frameIndex = i;
                break;
            }
        }

        // If RAM is full, evict the oldest resident frame (FIFO).
        if (frameIndex == frames.size())
        {
            while (!fifoFrames.empty())
            {
                const size_t candidate = fifoFrames.front();
                fifoFrames.pop_front();
                if (candidate < frames.size() && frames[candidate].occupied)
                {
                    frameIndex = candidate;
                    evictFrame(frameIndex);
                    break;
                }
            }
        }

        if (frameIndex == frames.size())
            return false;

        Frame &frame = frames[frameIndex];
        frame.occupied = true;
        frame.owner = process;
        frame.pageIndex = pageIndex;
        frame.words = readPageRecord(process->id, pageIndex);

        pte.frameNumber = static_cast<int>(frameIndex);
        pte.isValid = true;
        pte.isDirty = false;
        fifoFrames.push_back(frameIndex);
        ++pagesPagedIn;
        return true;
    }

public:
    struct Stats
    {
        uint64_t totalBytes = 0;
        uint64_t usedBytes = 0;
        uint64_t freeBytes = 0;
        uint64_t activeBytes = 0;
        uint64_t inactiveBytes = 0;
        uint64_t pagesPagedIn = 0;
        uint64_t pagesPagedOut = 0;
    };

    bool initialize(uint64_t memoryBytes, uint64_t pageSize,
                    const std::string &backingPath = "csopesy-backing-store.txt")
    {
        if (memoryBytes == 0 || pageSize == 0 ||
            memoryBytes % pageSize != 0)
            return false;

        std::lock_guard<std::mutex> lock(mutex);
        totalBytes = memoryBytes;
        pageBytes = pageSize;
        backingStorePath = backingPath;
        frames.assign(static_cast<size_t>(memoryBytes / pageSize), Frame{});
        fifoFrames.clear();
        pagesPagedIn = 0;
        pagesPagedOut = 0;

        std::ofstream backing(backingStorePath, std::ios::out | std::ios::trunc);
        if (!backing)
            return false;
        backing << "# CSOPESY demand-paging backing store\n";
        backing << "# PAGE <process-id> <page-index> <word-count>, followed by <byte-offset> <uint16-value>\n";
        backing << "# CONTEXT <process-id> <program-counter> <remaining-commands> <variable-count> followed by <name> <value> pairs\n";
        return true;
    }

    void registerProcess(const std::shared_ptr<Process> &process)
    {
        if (!process)
            return;
        std::lock_guard<std::mutex> lock(mutex);
        const size_t pageCount = static_cast<size_t>(
            (process->memorySize + pageBytes - 1) / pageBytes);
        process->pageTable.clear();
        process->pageTable.reserve(pageCount);
        for (size_t page = 0; page < pageCount; ++page)
            process->pageTable.emplace(static_cast<uint32_t>(page), PageTableEntry{});

        // Initially, every virtual page has a zero-filled backing-store record.
        // Its page-table entry remains invalid until the first demand-page fault.
        std::ofstream backing(backingStorePath, std::ios::app);
        if (backing)
        {
            for (size_t page = 0; page < pageCount; ++page)
                backing << "PAGE " << std::quoted(process->id)
                        << " " << page << " 0\n";
        }
    }

    bool touchInstructionPage(const std::shared_ptr<Process> &process)
    {
        std::lock_guard<std::mutex> lock(mutex);
        return ensureResidentLocked(process, 0);
    }

    bool readWord(const std::shared_ptr<Process> &process,
                  uint32_t address, uint16_t &value)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!process || address + sizeof(uint16_t) > process->memorySize)
            return false;

        const size_t pageIndex = static_cast<size_t>(address / pageBytes);
        const uint32_t offset = static_cast<uint32_t>(address % pageBytes);
        if (!ensureResidentLocked(process, pageIndex))
            return false;

        const int frameNumber = process->pageTable[pageIndex].frameNumber;
        const auto &words = frames[static_cast<size_t>(frameNumber)].words;
        auto it = words.find(offset);
        value = (it == words.end()) ? 0 : it->second;
        return true;
    }

    bool writeWord(const std::shared_ptr<Process> &process,
                   uint32_t address, uint16_t value)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!process || address + sizeof(uint16_t) > process->memorySize)
            return false;

        const size_t pageIndex = static_cast<size_t>(address / pageBytes);
        const uint32_t offset = static_cast<uint32_t>(address % pageBytes);
        if (!ensureResidentLocked(process, pageIndex))
            return false;

        const int frameNumber = process->pageTable[pageIndex].frameNumber;
        Frame &frame = frames[static_cast<size_t>(frameNumber)];
        frame.words[offset] = value;
        process->pageTable[pageIndex].isDirty = true;
        return true;
    }

    // Save the PCB execution context at a scheduling boundary.
    void saveContext(const std::shared_ptr<Process> &process)
    {
        if (!process)
            return;
        std::lock_guard<std::mutex> lock(mutex);
        std::ofstream out(backingStorePath, std::ios::app);
        if (!out)
            return;

        out << "CONTEXT " << std::quoted(process->id) << " "
            << process->programCounter.load() << " "
            << process->remainingCommands.load() << " "
            << process->variables.size();
        for (const auto &variable : process->variables)
            out << " " << std::quoted(variable.first) << " " << variable.second;
        out << "\n";
    }

    // Restore the latest serialized PCB context before the process is scheduled.
    // The in-memory PCB remains the live copy; this read validates/preserves the
    // serialized state and restores its execution counters and symbol table.
    void restoreContext(const std::shared_ptr<Process> &process)
    {
        if (!process)
            return;
        std::lock_guard<std::mutex> lock(mutex);
        std::ifstream in(backingStorePath);
        if (!in)
            return;

        bool found = false;
        size_t latestPC = process->programCounter.load();
        uint64_t latestRemaining = process->remainingCommands.load();
        std::unordered_map<std::string, uint16_t> latestVariables;
        std::string line;

        while (std::getline(in, line))
        {
            std::istringstream record(line);
            std::string type, pid;
            if (!(record >> type) || type != "CONTEXT")
                continue;

            size_t pc = 0;
            uint64_t remaining = 0;
            size_t variableCount = 0;
            if (!(record >> std::quoted(pid) >> pc >> remaining >> variableCount))
                continue;

            std::unordered_map<std::string, uint16_t> variables;
            for (size_t i = 0; i < variableCount; ++i)
            {
                std::string name;
                uint16_t value = 0;
                if (!(record >> std::quoted(name) >> value))
                    break;
                variables[name] = value;
            }

            if (pid == process->id)
            {
                found = true;
                latestPC = pc;
                latestRemaining = remaining;
                latestVariables = std::move(variables);
            }
        }

        if (found)
        {
            process->programCounter = latestPC;
            process->remainingCommands = latestRemaining;
            process->variables = std::move(latestVariables);
        }
    }

    void releaseProcess(const std::shared_ptr<Process> &process)
    {
        if (!process)
            return;
        std::lock_guard<std::mutex> lock(mutex);
        for (size_t i = 0; i < frames.size(); ++i)
        {
            if (frames[i].occupied && frames[i].owner &&
                frames[i].owner->id == process->id)
                frames[i] = Frame{};
        }
        for (auto &pte : process->pageTable)
            pte.second = PageTableEntry{};

        std::deque<size_t> retained;
        for (size_t index : fifoFrames)
        {
            if (index < frames.size() && frames[index].occupied)
                retained.push_back(index);
        }
        fifoFrames.swap(retained);
    }

    Stats getStats() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        Stats result;
        result.totalBytes = totalBytes;
        result.pagesPagedIn = pagesPagedIn;
        result.pagesPagedOut = pagesPagedOut;
        for (const auto &frame : frames)
            if (frame.occupied)
                result.usedBytes += pageBytes;
        result.freeBytes = (result.totalBytes >= result.usedBytes)
            ? result.totalBytes - result.usedBytes : 0;
        result.activeBytes = result.usedBytes;
        result.inactiveBytes = result.freeBytes;
        return result;
    }

    uint64_t getProcessResidentBytes(const Process &process) const
    {
        std::lock_guard<std::mutex> lock(mutex);
        uint64_t bytes = 0;
        for (const auto &entry : process.pageTable)
            if (entry.second.isValid && entry.second.frameNumber >= 0)
                bytes += pageBytes;
        return std::min<uint64_t>(bytes, process.memorySize);
    }
};
