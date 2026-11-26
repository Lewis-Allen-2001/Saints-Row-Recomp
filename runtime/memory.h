#pragma once
#include <cstdint>
#include <map>
#include <mutex>

// First-fit allocator over a range of guest addresses, with merging of free blocks.
// Freed memory is decommitted on the host, so it comes back zero-filled and the PC gets the RAM back.
class GuestRegion
{
public:
    GuestRegion(const char* name, uint32_t lo, uint32_t hi) : m_name(name), m_lo(lo), m_hi(hi) { m_free[lo] = hi - lo; }
    uint32_t Alloc(uint32_t size, uint32_t align);
    uint32_t AllocAt(uint32_t addr, uint32_t size);               // reserve a specific address (0 if taken)
    uint32_t Free(uint32_t addr);                                 // returns the size freed (0 if unknown)
    bool Query(uint32_t addr, uint32_t& base, uint32_t& size, bool& used);
    bool Contains(uint32_t addr) const { return addr >= m_lo && addr < m_hi; }
    uint64_t UsedBytes() const { return m_usedBytes; }
    uint64_t TotalBytes() const { return (uint64_t)m_hi - m_lo; }
private:
    void InsertFree(uint32_t a, uint32_t size);
    const char* m_name; uint32_t m_lo, m_hi;
    std::mutex m_mutex;
    std::map<uint32_t, uint32_t> m_free, m_used;                  // start -> size
    uint64_t m_usedBytes = 0;
    bool m_warned = false;
};

extern GuestRegion g_virtualRegion;    // 0x40000000 - 0x70000000  (NtAllocateVirtualMemory, XamAlloc)
extern GuestRegion g_physicalRegion;   // 0xA0000000 - 0xC0000000  (MmAllocatePhysicalMemoryEx; phys = addr - 0xA0000000)
