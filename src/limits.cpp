// limits.cpp - step, time and memory limits for untrusted scripts.
//
// Steps are counted down in VM::fuel by the interpreter's safepoints (loops and
// calls) and by VM::charge in library functions whose work grows with their
// input. Fuel is handed out in slices so the clock is only read now and then.
// Memory is what the garbage collector accounts for: objects when they are
// linked, containers again whenever they reallocate (VM::resized).
//
// Hitting a limit throws a fatal ScriptError. No script handler sees it, and
// `stop` keeps fuel below zero, so script code that is still on the C++ stack
// (the parent of a coroutine) stops at its next safepoint too.
#include "internal.h"

#include <algorithm>

namespace tp {

using Clock = std::chrono::steady_clock;

static double millisSince(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}

void VM::setLimits(const TaipanLimits& l) {
    limits = l;
    heapLimit = l.maxHeapBytes ? std::min(l.maxHeapBytes, SIZE_MAX / 4) : SIZE_MAX;
    // Collect early enough that garbage does not eat the budget.
    minorLimit = std::min<size_t>(2u << 20, heapLimit / 8);
    minMajorLimit = std::min<size_t>(8u << 20, heapLimit / 2);
    majorLimit = std::min(majorLimit, std::max(minMajorLimit, oldBytes));
    resetBudget();
}

void VM::resetBudget() {
    stop = TaipanStop::None;
    usedMillis = 0;
    runStart = Clock::now();
    if (limits.maxSteps <= 0 && limits.maxMillis <= 0) {
        fuel = kUnlimited;
        fuelLeft = 0;
        return;
    }
    fuelLeft = limits.maxSteps > 0 ? std::min(limits.maxSteps, kUnlimited) : kUnlimited;
    fuel = std::min(kSlice, fuelLeft);
    fuelLeft -= fuel;
}

void VM::enterRun() {
    if (running++ > 0) return;
    runStart = Clock::now();
    char here = 0;
    stackBase = reinterpret_cast<uintptr_t>(&here);
}

void VM::leaveRun() {
    if (--running > 0) return;
    usedMillis += millisSince(runStart);
    // A deep recursion must not hold its stack against the limit forever.
    if (heapLimit != SIZE_MAX && mainThread->stack.empty() && mainThread->stack.cap > 1024) {
        mainThread->stack.release();
        resized(mainThread, sizeof(ObjThread));
    }
}

void VM::checkBudget() {
    if (!enforcing()) return; // fuel stays below zero: the next safepoint asks again
    if (stop != TaipanStop::None) raiseStop(stop);
    if (limits.maxMillis > 0 && usedMillis + millisSince(runStart) > limits.maxMillis) raiseStop(TaipanStop::Time);
    int64_t take = std::min(kSlice - fuel, fuelLeft); // fuel < 0: pay back what charge() overdrew
    fuelLeft -= take;
    fuel += take;
    if (fuel < 0) raiseStop(TaipanStop::Steps);
}

void VM::enforceHeap() {
    if (!enforcing()) return;
    size_t before = objectCount;
    fullCollect();
    if (heapBytes() > heapLimit) raiseStop(TaipanStop::Memory);
    charge(before / 8); // living just under the limit means collecting all the time
}

void VM::raiseStop(TaipanStop why) {
    stop = why;
    fuel = -1;
    raising = true;
    ScriptError e;
    e.fatal = true;
    if (why == TaipanStop::Memory) {
        e.title = "memory limit reached";
        e.label = "the script uses more than " + std::to_string(limits.maxHeapBytes / 1024) + " KB";
    } else if (why == TaipanStop::Time) {
        e.title = "time limit reached";
        e.label = "the script ran for too long (endless loop?)";
    } else {
        e.title = "step limit reached";
        e.label = "the script did more than " + std::to_string(limits.maxSteps) + " steps (endless loop?)";
    }
    e.payload = strv(e.label);
    locate(e);
    raising = false;
    throw e;
}

void VM::resized(Obj* o, size_t bytes) {
    size_t& total = o->old ? oldBytes : youngBytes;
    total -= std::min(total, o->gcSize);
    total += bytes;
    if (bytes > o->gcSize) debt += bytes - o->gcSize;
    o->gcSize = bytes;
    accounted();
}

void VM::dictPut(ObjDict* d, const Value& k, const Value& v) {
    size_t cap = d->entries.capacity();
    // an entry, plus a node and a bucket in the index
    constexpr size_t kEntry = sizeof(std::pair<Value, Value>) + sizeof(std::pair<Value, size_t>) + 4 * sizeof(void*);
    if (d->entries.size() == cap) heapExtra(std::max<size_t>(cap, 8) * kEntry);
    d->put(k, v);
    if (d->entries.capacity() != cap) {
        charge(d->entries.size() / 4);
        resized(d, sizeof(ObjDict) + d->entries.capacity() * kEntry);
    }
}

} // namespace tp
