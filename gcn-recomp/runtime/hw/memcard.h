#pragma once
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class MemCard {
public:
    MemCard(const std::string& path, uint32_t size_mbit);
    ~MemCard();
    void select();
    // Returns true if the card raises its (EXI) interrupt, e.g. after erase/program.
    bool deselect();
    uint8_t transfer(uint8_t in, bool reading);
    // Hands the card to the writer thread, which puts it on disk (flush), and waits for
    // the writer to have written everything handed to it (sync).
    void flush();
    void sync();
    void format();
    void write_serial(uint8_t* header);

private:
    std::string path_;
    uint32_t size_mbit_;
    std::vector<uint8_t> data_;
    uint8_t status_;
    uint32_t pos_ = 0;
    uint8_t cmd_ = 0;
    uint32_t addr_ = 0;
    std::vector<uint8_t> prog_;
    bool int_enabled_ = true;
    bool dirty_ = false;

    // The file is written on a thread of its own: a save programs the card a 128-byte page
    // at a time, and writing the whole image for each page on the guest thread put the host
    // tens of milliseconds behind (see flush in memcard.cpp).
    void writer_main();
    void write_file(const std::vector<uint8_t>& image);
    std::mutex m_;                  // data_ while the writer copies it, and the fields below
    std::condition_variable cv_;
    bool pending_ = false;          // handed over and not yet copied
    bool writing_ = false;
    bool stop_ = false;
    std::thread writer_;
};
