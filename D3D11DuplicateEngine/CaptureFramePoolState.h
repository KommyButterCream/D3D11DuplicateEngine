#pragma once

#include <array> // for std::array
#include <atomic> // for std::atomic_uint64_t
#include <condition_variable> // for std::condition_variable
#include <cstddef> // for std::size_t
#include <cstdint> // for std::uint64_t
#include <mutex> // for std::mutex, std::lock_guard, std::unique_lock

// GPU 객체와 분리한 슬롯 소유권 관리. 잠금은 상태 변경 중에만 유지한다.
class CaptureFramePoolState
{
public:
    static constexpr std::size_t SlotCount = 4;
    static constexpr std::size_t MaxLeases = 64;

    struct Lease
    {
        int slotId = -1;
        std::uint64_t frameId = 0;
        std::uint64_t generation = 0;
        std::uint64_t leaseId = 0;
        bool operator==(const Lease&) const = default;
    };

    // 생산자 종료 및 기존 lease 반납 후에만 새 generation을 시작한다.
    bool Begin()
    {
        std::lock_guard lock(m_mutex);
        if (m_open || m_leaseCount != 0)
            return false;
        m_slots = {};
        m_leases = {};
        m_latest = -1;
        m_frameId = 0;
        m_nextLeaseId = 0;
        m_generation = ++s_generation;
        m_open = true;
        return true;
    }

    void Close()
    {
        std::lock_guard lock(m_mutex);
        m_open = false;
    }

    void Drain()
    {
        std::unique_lock lock(m_mutex);
        m_drained.wait(lock, [this] { return m_leaseCount == 0; });
    }

    int Reserve()
    {
        std::lock_guard lock(m_mutex);
        if (!m_open)
            return -1;
        for (std::size_t offset = 1; offset <= SlotCount; ++offset)
        {
            const int index = (m_latest + static_cast<int>(offset)) % static_cast<int>(SlotCount);
            Slot& slot = m_slots[index];
            // 새 발행이 성공할 때까지 정지 화면의 최신 프레임을 보존한다.
            if (index == m_latest || slot.busy || slot.references != 0)
                continue;
            slot.busy = true;
            return index;
        }
        return -1;
    }

    // GPU 작업을 제출하지 않은 경우에만 예약을 되돌릴 수 있다.
    void CancelReservation(int index)
    {
        std::lock_guard lock(m_mutex);
        m_slots[index].busy = false;
    }

    bool Publish(int index)
    {
        std::lock_guard lock(m_mutex);
        if (!m_open || index < 0 || index >= static_cast<int>(SlotCount) || !m_slots[index].busy)
            return false;
        Slot& slot = m_slots[index];
        slot.frameId = ++m_frameId;
        slot.busy = false;
        m_latest = index;
        return true;
    }

    Lease Acquire()
    {
        std::lock_guard lock(m_mutex);
        if (!m_open || m_latest < 0)
            return {};
        for (Lease& entry : m_leases)
        {
            if (entry.leaseId != 0)
                continue;
            entry = {m_latest, m_slots[m_latest].frameId, m_generation, ++m_nextLeaseId};
            ++m_slots[m_latest].references;
            ++m_leaseCount;
            return entry;
        }
        return {};
    }

    // 검증 및 COM 참조 반납을 슬롯 재사용/풀 파괴보다 먼저 끝낸다.
    template <typename ReleaseResource>
    bool Release(const Lease& lease, ReleaseResource releaseResource)
    {
        std::lock_guard lock(m_mutex);
        if (lease.leaseId == 0 || lease.generation != m_generation)
            return false;
        for (Lease& entry : m_leases)
        {
            if (!(entry == lease))
                continue;
            if (!releaseResource(entry.slotId))
                return false;
            --m_slots[entry.slotId].references;
            entry = {};
            if (--m_leaseCount == 0)
                m_drained.notify_all();
            return true;
        }
        return false;
    }

private:
    struct Slot
    {
        std::uint64_t frameId = 0;
        std::size_t references = 0;
        bool busy = false;
    };

    inline static std::atomic_uint64_t s_generation = 0;
    std::mutex m_mutex;
    std::condition_variable m_drained;
    std::array<Slot, SlotCount> m_slots = {};
    std::array<Lease, MaxLeases> m_leases = {};
    std::size_t m_leaseCount = 0;
    std::uint64_t m_generation = 0;
    std::uint64_t m_frameId = 0;
    std::uint64_t m_nextLeaseId = 0;
    int m_latest = -1;
    bool m_open = false;
};
