#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "runtime.h"
#include "memory.h"

GuestRegion g_virtualRegion("virtual", 0x40000000, 0x70000000);
GuestRegion g_physicalRegion("physical", 0xA0000000, 0xC0000000);

void GuestRegion::InsertFree(uint32_t a, uint32_t size)
{
    auto next = m_free.lower_bound(a);
    if (next != m_free.end() && a + size == next->first) { size += next->second; next = m_free.erase(next); }
    if (next != m_free.begin())
    {
        auto prev = std::prev(next);
        if (prev->first + prev->second == a) { prev->second += size; return; }
    }
    m_free[a] = size;
}

uint32_t GuestRegion::Alloc(uint32_t size, uint32_t align)
{
    size = (size + 0xFFF) & ~0xFFFu;
    if (!size) size = 0x1000;
    if (align < 0x1000) align = 0x1000;
    std::lock_guard<std::mutex> lk(m_mutex);
    for (auto it = m_free.begin(); it != m_free.end(); ++it)
    {
        uint32_t start = it->first; uint64_t end = (uint64_t)start + it->second;
        uint64_t a = ((uint64_t)start + align - 1) & ~(uint64_t)(align - 1);
        if (a + size > end) continue;
        m_free.erase(it);
        if (a > start) m_free[start] = (uint32_t)(a - start);
        if (a + size < end) m_free[(uint32_t)(a + size)] = (uint32_t)(end - a - size);
        m_used[(uint32_t)a] = size; m_usedBytes += size;
        if (size <= (64u << 20)) EnsureCommitted((uint32_t)a, size);
        return (uint32_t)a;
    }
    if (!m_warned) { m_warned = true; Log("!! out of %s memory (asked 0x%X, %llu MB in use)\n", m_name, size, (unsigned long long)(m_usedBytes >> 20)); }
    return 0;
}

uint32_t GuestRegion::AllocAt(uint32_t addr, uint32_t size)
{
    size = (size + 0xFFF) & ~0xFFFu; addr &= ~0xFFFu;
    std::lock_guard<std::mutex> lk(m_mutex);
    auto it = m_free.upper_bound(addr);
    if (it == m_free.begin()) return 0;
    --it;
    uint32_t start = it->first; uint64_t end = (uint64_t)start + it->second;
    if ((uint64_t)addr + size > end) return 0;
    m_free.erase(it);
    if (addr > start) m_free[start] = addr - start;
    if ((uint64_t)addr + size < end) m_free[addr + size] = (uint32_t)(end - addr - size);
    m_used[addr] = size; m_usedBytes += size;
    if (size <= (64u << 20)) EnsureCommitted(addr, size);
    return addr;
}

uint32_t GuestRegion::Free(uint32_t addr)
{
    uint32_t size;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        auto it = m_used.find(addr);
        if (it == m_used.end()) return 0;
        size = it->second; m_used.erase(it); m_usedBytes -= size;
        InsertFree(addr, size);
    }
    // Zero-fill again on next touch. (Physical memory is a shared mapping that can't be decommitted
    // page by page, so it keeps its old contents; the Xbox doesn't clear it either.)
    if (this != &g_physicalRegion) VirtualFree(g_base + addr, size, MEM_DECOMMIT);
    return size;
}

bool GuestRegion::Query(uint32_t addr, uint32_t& base, uint32_t& size, bool& used)
{
    std::lock_guard<std::mutex> lk(m_mutex);
    auto it = m_used.upper_bound(addr);
    if (it != m_used.begin())
    {
        auto u = std::prev(it);
        if (addr < u->first + u->second) { base = u->first; size = u->second; used = true; return true; }
    }
    auto f = m_free.upper_bound(addr);
    if (f != m_free.begin())
    {
        auto u = std::prev(f);
        if (addr < u->first + u->second) { base = u->first; size = u->second; used = false; return true; }
    }
    return false;
}
