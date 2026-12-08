#pragma once

#include <array> // for std::array
#include <atomic> // for std::atomic_uint64_t
#include <condition_variable> // for std::condition_variable
#include <cstddef> // for std::size_t
#include <cstdint> // for std::uint64_t
#include <mutex> // for std::mutex, std::lock_guard, std::unique_lock

#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

#include "CommonTypes.h"

// GPU 리소스와 슬롯 사용권을 소유한다.
// 실행 중에는 상태 변경을 잠그며, 리소스 생성·해제는 닫힌 풀에서 수행한다.
class CaptureFramePool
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

    // 생산자가 GPU 복사 완료를 확인한 슬롯만 발행한다.
    bool Publish(int index, const DXGI_OUTDUPL_FRAME_INFO& frameInfo = {})
    {
        std::lock_guard lock(m_mutex);

        if (!m_open ||
            index < 0 ||
            index >= static_cast<int>(SlotCount) ||
            !m_slots[index].busy)
        {
            return false;
        }

        m_resources[index].frameInfo = frameInfo;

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

    // 빌려주는 핸들이므로 호출자가 CloseHandle하지 않는다.
    // 조회와 사용은 호스트가 리소스 생성·해제와 직렬화해야 한다.
    HANDLE GetSharedHandle(std::size_t index) const
    {
        if (index >= SlotCount)
        {
            return nullptr;
        }

        return m_resources[index].sharedHandle.Get();
    }

    HRESULT CreateResources(ID3D11Device& device, UINT width, UINT height);
    HRESULT DestroyResources();

    CapturedFrameHandle AcquireFrame();
    bool ReleaseFrame(CapturedFrameHandle& handle);

    HRESULT CheckCopyCompleted(ID3D11DeviceContext& context, int slotId);

    HRESULT SubmitCopy(ID3D11DeviceContext& context, int slotId, ID3D11Texture2D& source);

    HRESULT AcquireSlotMutex(int slotId, DWORD timeoutMs);
    HRESULT ReleaseSlotMutex(int slotId);

private:
    // nullptr 을 빈 값으로 사용하는 NT 공유 HANDLE 의 소유 타입
    // 복사 금지, 소멸할 때 보유한 Handle 을 자동으로 닫는다.
    using SharedTextureHandle = Microsoft::WRL::Wrappers::HandleT<Microsoft::WRL::Wrappers::HandleTraits::HANDLENullTraits>;
    
    struct CapturedFrameSlot
    {
    	SharedTextureHandle sharedHandle;
    
    	Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    	Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyedMutex;
    	Microsoft::WRL::ComPtr<ID3D11Query> copyDoneQuery;
    
    	DXGI_OUTDUPL_FRAME_INFO frameInfo = {};
    };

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

    // 텍스처, keyed mutex, 완료 쿼리와 공유 HANDLE을 소유한다.
    std::array<CapturedFrameSlot, SlotCount> m_resources;

    std::size_t m_leaseCount = 0;
    std::uint64_t m_generation = 0;
    std::uint64_t m_frameId = 0;
    std::uint64_t m_nextLeaseId = 0;
    int m_latest = -1;
    bool m_open = false;
};
