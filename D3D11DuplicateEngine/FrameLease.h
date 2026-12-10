#pragma once

#include <cstdint> // for std::int32_t, std::uint64_t

#include "CommonTypes.h"

class CaptureFramePool;

// 프레임 사용권 하나를 소유하고 소멸 시 반납한다.
// 풀은 이 객체의 반납이 끝날 때까지 살아 있어야 한다.
class FrameLease
{
public:
    FrameLease() noexcept = default;
    D3D11_DUPLICATE_ENGINE_API ~FrameLease() noexcept;

    FrameLease(const FrameLease&) = delete;
    FrameLease& operator=(const FrameLease&) = delete;

    D3D11_DUPLICATE_ENGINE_API FrameLease(FrameLease&& other) noexcept;
    D3D11_DUPLICATE_ENGINE_API FrameLease& operator=(FrameLease&& other) noexcept;

    D3D11_DUPLICATE_ENGINE_API explicit operator bool() const noexcept;

    // 빌린 포인터다. 호출자가 Release하지 않으며 사용권 유지 중에만 사용한다.
    D3D11_DUPLICATE_ENGINE_API ID3D11Texture2D* GetTexture() const noexcept;

    D3D11_DUPLICATE_ENGINE_API std::int32_t GetSlotId() const noexcept;

    D3D11_DUPLICATE_ENGINE_API std::uint64_t GetFrameId() const noexcept;

    D3D11_DUPLICATE_ENGINE_API std::uint64_t GetGeneration() const noexcept;

    // 사용권을 반납하고 빈 상태로 만든다. 빈 객체에도 호출할 수 있다.
    D3D11_DUPLICATE_ENGINE_API void Reset() noexcept;

private:
    friend class CaptureFramePool;

    // 풀이 확보한 텍스처 참조와 사용권을 인계받는다.
    FrameLease(CaptureFramePool& pool,
        ID3D11Texture2D* texture,
        std::int32_t slotId, 
        std::uint64_t frameId,
        std::uint64_t generation,
        std::uint64_t leaseId) noexcept;

    CaptureFramePool* m_pool = nullptr;     // 사용권을 반납할 풀
    ID3D11Texture2D* m_texture = nullptr;   // 사용할 텍스처
    std::int32_t m_slotId = -1;             // 텍스처가 들어 있는 슬롯 번호
    std::uint64_t m_frameId = 0;            // 어떤 발행 프레임인지 나타내는 번호
    std::uint64_t m_generation = 0;         // 풀이 몇 번째 실행 회차인지 나타내는 값
    std::uint64_t m_leaseId = 0;            // 이번 사용권을 구별하는 고유 번호
};
