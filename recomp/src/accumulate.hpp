// State a program moves on a step at a time, found without running it.
//
// A game written for a fixed step moves things by loading a value, adding to
// it (or scaling it), and storing it back in the same place, once a step:
// a position by its speed, a phase by its rate, a timer by one. Run at
// another frame rate, each of those needs the frame's share of the step.
// What is set outright (a height from the ground's, a matrix from an angle)
// follows on its own.
//
// find_updates() finds the first kind in a function: a load from a place (an
// object's field, an element, a global), then only adding, subtracting or
// scaling, then a store of the result to the same place. The value is
// followed forward through the function's branches (a clamp between the add
// and the store is still found); what flows together is kept if either path
// carries it, so the result is a list of candidates, each to be read, not a
// proof.
//
// find_processes() finds the game engine's process profiles (the Wind
// Waker's: a kind number, an object size and method tables, one per actor
// type and other process), and owners() says which kinds' own methods reach
// each function: the code of one actor, or code many share.
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "cfg.hpp"
#include "lift.hpp"

namespace qilin {

enum class UpdateWidth : uint8_t { f32, f64, s16, u16, u8, w32, pair };  // pair: two floats (a paired-single load and store)
enum class UpdatePlace : uint8_t { field, element, global };

struct Update {
    uint32_t function = 0;
    uint32_t load_at = 0, store_at = 0;
    UpdateWidth width = UpdateWidth::f32;
    UpdatePlace place = UpdatePlace::field;
    unsigned base = 0, index = 0;  // registers: a field's base; an element's base and index
    int32_t offset = 0;            // a field's
    uint32_t address = 0;          // a global's
    bool added = false;            // something was added or subtracted
    bool scaled = false;           // it was multiplied, divided or shifted down
    bool eased = false;            // what was added came from the value itself (a share of the way to a target)
    bool constant = false;         // only constants were added (integers): their sum in `by`
    int32_t by = 0;
    bool in_loop = false;          // inside a loop of the function (an element each, or a sum)
};

std::vector<Update> find_updates(const Cfg& cfg, const Function& f);
std::string describe(const Update& u);

// A process profile: { layer, list and priority, kind (16 bits), the leaf
// process's method table, the object's size, ..., the class's method table,
// ..., the process's own method table }. A method table is five functions:
// create, delete, execute, is-delete, draw.
struct ProcessProfile {
    uint32_t at = 0;
    unsigned kind = 0;
    uint32_t size = 0;
    uint32_t leaf_methods = 0, class_methods = 0, own_methods = 0;
    std::array<uint32_t, 5> methods{};  // the own table's entries (0: none)
};
std::vector<ProcessProfile> find_processes(const Cfg& cfg);

// For each function, the kinds whose own methods reach it by direct calls,
// tail calls or falling through (sorted), and `near`: for a function none
// reaches, the kind owning alone the nearest reached functions on both sides
// of it (an actor's code is together: its states are called through
// pointers), or -1.
struct Owners {
    std::map<uint32_t, std::vector<unsigned>> reached;
    std::map<uint32_t, int> near;
};
Owners owners(const Cfg& cfg, const std::vector<ProcessProfile>& processes);

// The stores to pass through the runtime (rt::stepped), by address, with
// the code it is given: what is stored (rt::kStepped*, the low four bits) and
// the kind whose code it is above them (kSharedKind: several kinds'). Taken:
// floats and 16-bit values however they are updated, and counts by one of
// any width, in code that one kind owns or at most eight share. Not taken:
// the rest of the program (the engine's own counts, the libraries), and
// 8-bit and 32-bit values other than counts by one (sizes, pointers).
inline constexpr uint32_t kSharedKind = 0xFFFF;
std::map<uint32_t, uint32_t> stepped_stores(const Cfg& cfg);

// Calls that update a vector in place through a helper: a small function
// that only loads floats through one or two pointer arguments, adds,
// subtracts or scales them, and stores three floats through another (the
// SDK's vector add, subtract and scale). A call of one from the processes'
// code may be `position += speed` (the result's pointer one of the inputs'):
// which, only the registers at run time say, so the lifter wraps each such
// call and the runtime looks. By the call's address.
std::map<uint32_t, SteppedCall> stepped_calls(const Cfg& cfg);

// The whole report: every update, under the kind that owns its function,
// then those in code several kinds share, then the rest of the program.
std::string updates_report(const Cfg& cfg);

}  // namespace qilin
