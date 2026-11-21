// coreinit's file system (fs.cpp).
#pragma once

#include <cstdint>
#include <filesystem>

#include "title.hpp"

namespace windwaker {

// The volumes: the title's content/, code/ and meta/ from `files`, and save/
// in `save_folder` (made if missing).
void init_fs(const qilin::GameFiles& files, const std::filesystem::path& save_folder);
void provide_fs();

// Posts a 16-byte message (at `message` in guest memory) to an OSMessageQueue
// without blocking, as the system does; false if the queue is full (sync.cpp).
bool post_message(uint32_t queue, uint32_t message);

}  // namespace windwaker
