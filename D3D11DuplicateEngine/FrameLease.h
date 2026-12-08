#pragma once

#include <cstdint> // for std::uint64_t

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

public:
    D3D11_DUPLICATE_ENGINE_API explicit operator bool() const noexcept;

    // 빌린 포인터다. 호출자가 Release하지 않으며 사용권 유지 중에만 사용한다.
    D3D11_DUPLICATE_ENGINE_API ID3D11Texture2D* GetTexture() const noexcept;

    D3D11_DUPLICATE_ENGINE_API LONG GetSlotId() const noexcept;

    D3D11_DUPLICATE_ENGINE_API std::uint64_t GetFrameId() const noexcept;

    D3D11_DUPLICATE_ENGINE_API std::uint64_t GetGeneration() const noexcept;

    // 사용권을 반납하고 빈 상태로 만든다. 빈 객체에도 호출할 수 있다.
    D3D11_DUPLICATE_ENGINE_API void Reset() noexcept;

private:
    friend class CaptureFramePool;

    // 풀이 발급한 사용권을 인계받는다. 새 사용권을 추가하지 않는다.
    FrameLease(CaptureFramePool& pool, CapturedFrameHandle handle) noexcept;

    CaptureFramePool* m_pool = nullptr;
    CapturedFrameHandle m_handle = {};
};