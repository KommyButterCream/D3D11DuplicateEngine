#include "pch.h"
#include "CaptureFramePool.h"

#include <array>   // for std::array
#include <mutex>   // for std::mutex, std::lock_guard, std::unique_lock
#include <cstdint> // for std::int32_t
#include <utility> // for std::move

using Microsoft::WRL::ComPtr;

HRESULT CaptureFramePool::CreateResources(ID3D11Device& device, UINT width, UINT height)
{
	// 슬롯별 공유 텍스처와 GPU 동기화 리소스를 생성한다.
	if (width == 0 || height == 0)
	{
		return E_INVALIDARG;
	}

	std::lock_guard<std::mutex> lock(m_mutex);

	if (m_open || m_leaseCount != 0)
	{
		return DXGI_ERROR_INVALID_CALL;
	}

	std::array<CapturedFrameSlot, SlotCount> resources;

	for (auto& frameSlot : resources)
	{
		D3D11_TEXTURE2D_DESC desc = {};
		desc.Width = width;
		desc.Height = height;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		// 별도 device와 공유하고 GPU 접근을 직렬화한다.
		desc.MiscFlags =
			D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
			D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

		HRESULT hr = device.CreateTexture2D(&desc, nullptr, frameSlot.texture.GetAddressOf());
		if (FAILED(hr))
		{
			return hr;
		}

		ComPtr<IDXGIResource1> dxgiResource;
		hr = frameSlot.texture->QueryInterface(IID_PPV_ARGS(dxgiResource.GetAddressOf()));
		if (FAILED(hr) || !dxgiResource)
		{
			return FAILED(hr) ? hr : E_POINTER;
		}

		hr = dxgiResource->CreateSharedHandle(
			nullptr,
			DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
			nullptr,
			frameSlot.sharedHandle.ReleaseAndGetAddressOf());

		if (FAILED(hr) || !frameSlot.sharedHandle.IsValid())
		{
			return FAILED(hr) ? hr : E_HANDLE;
		}

		hr = frameSlot.texture->QueryInterface(IID_PPV_ARGS(frameSlot.keyedMutex.ReleaseAndGetAddressOf()));
		if (FAILED(hr) || !frameSlot.keyedMutex)
		{
			return FAILED(hr) ? hr : E_POINTER;
		}

		// 생산자가 발행 전에 GPU 복사 완료를 확인한다.
		{
			D3D11_QUERY_DESC queryDesc = {};
			queryDesc.Query = D3D11_QUERY_EVENT;
			hr = device.CreateQuery(&queryDesc, frameSlot.copyDoneQuery.ReleaseAndGetAddressOf());
			if (FAILED(hr))
			{
				return hr;
			}
		}
	}

	m_resources = std::move(resources);
	return S_OK;
}

HRESULT CaptureFramePool::DestroyResources()
{
	// 풀이 닫히고 모든 사용권이 반납된 상태에서 GPU 리소스를 해제한다.
	std::lock_guard<std::mutex> lock(m_mutex);

	if (m_open || m_leaseCount != 0)
	{
		return DXGI_ERROR_INVALID_CALL;
	}

	for (CapturedFrameSlot& frameSlot : m_resources)
	{
		frameSlot.copyDoneQuery.Reset();
		frameSlot.keyedMutex.Reset();
		frameSlot.texture.Reset();
		frameSlot.sharedHandle.Close();
	}

	return S_OK;
}

bool CaptureFramePool::Begin()
{
    // 사용 상태 및 버퍼, 슬롯을 초기화하고 준비 설정
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_open || m_leaseCount != 0)
    {
        return false;
    }

    m_slots = {};
    m_leases = {};
    m_latest = -1;
    m_frameId = 0;
    m_nextLeaseId = 0;
    m_generation = ++s_generation;
    m_open = true;

    return true;
}

void CaptureFramePool::Close()
{
    // 새로운 예약·획득·발행을 차단
    // Lease 반납은 허용
    std::lock_guard<std::mutex> lock(m_mutex);
    m_open = false;
}

void CaptureFramePool::Drain()
{
    // 이미 빌려준 사용권이 모두 반납될 때까지 대기
    // 모든 Lease 가 반납될 때 까지 기다린다.
    // 마지막 Lease 가 반납될 때 notify_all 로 m_drained 가 깨어난다.
    std::unique_lock<std::mutex> lock(m_mutex);
    m_drained.wait(lock, [this] { return m_leaseCount == 0; });
}

std::int32_t CaptureFramePool::Reserve()
{
    // 생산자가 빈 슬롯 하나를 예약
    // 예약 후 해당 슬롯에 프레임 텍스처를 복사한다.

    std::lock_guard<std::mutex> lock(m_mutex);

    if (!m_open)
    {
        // Begin() 실패 시 예약도 불가능
        return -1;
    }

    for (std::size_t offset = 1; offset <= SlotCount; ++offset)
    {
        // 가장 최근에 사용된 슬롯 인덱스에 offset 을 더해가며
        // 사용 가능한 슬롯을 찾는다.
        // 1) 최신 슬롯이 아니고 (새 캡쳐가 실패하거나 화면 정지 시 기존 최신 화면 제공을 위해 필요)
        // 2) 생산자가 이미 예약하지 않앗고
        // 3) 소비자가 사용하지 않는 슬롯
        // 세 가지 조건을 만족해야 한다.

        const std::int32_t index = (m_latest + static_cast<std::int32_t>(offset)) % static_cast<std::int32_t>(SlotCount);

        Slot& slot = m_slots[index];

        // 새 발행이 성공할 때까지 정지 화면의 최신 프레임을 보존한다.
        if (index == m_latest || slot.busy || slot.references != 0)
        {
            continue;
        }

        // 찾으면 해당 슬롯을 busy 처리 한다.
        slot.busy = true;

        return index;
    }

    // 못찾은 경우 -1 반환
    return -1;
}

void CaptureFramePool::CancelReservation(std::int32_t index)
{
    // 생산자가 쓰려고 예약한 슬롯을 돌려놓음
    // GPU 작업을 제출하지 않은 예약을 취소

    std::lock_guard<std::mutex> lock(m_mutex);

    m_slots[index].busy = false;
}

HRESULT CaptureFramePool::LockSlotTexture(std::int32_t slotId, DWORD timeoutMs)
{
	// 지정한 슬롯의 공유 텍스처에 대한 keyed mutex를 제한 시간 동안 획득한다.
	if (slotId < 0 || slotId >= static_cast<std::int32_t>(SlotCount))
	{
		return E_INVALIDARG;
	}

	IDXGIKeyedMutex* mutex = m_resources[slotId].keyedMutex.Get();
	if (!mutex)
	{
		return E_POINTER;
	}

	return mutex->AcquireSync(FRAME_POOL_MUTEX_KEY, timeoutMs);
}

HRESULT CaptureFramePool::SubmitCopy(ID3D11DeviceContext& context, std::int32_t slotId, ID3D11Texture2D& source)
{
	// 원본 텍스처의 슬롯 복사와 완료 확인 쿼리를 GPU에 제출한다.
	if (slotId < 0 || slotId >= static_cast<std::int32_t>(SlotCount))
	{
		return E_INVALIDARG;
	}

	CapturedFrameSlot& slot = m_resources[slotId];
	if (!slot.texture || !slot.copyDoneQuery)
	{
		return E_POINTER;
	}

	context.CopyResource(slot.texture.Get(), &source);
	context.End(slot.copyDoneQuery.Get());

	context.Flush();

	return S_OK;
}

HRESULT CaptureFramePool::UnlockSlotTexture(std::int32_t slotId)
{
	// 지정한 슬롯의 공유 텍스처에 대한 keyed mutex를 해제한다.
	if (slotId < 0 || slotId >= static_cast<std::int32_t>(SlotCount))
	{
		return E_INVALIDARG;
	}

	IDXGIKeyedMutex* mutex = m_resources[slotId].keyedMutex.Get();
	if (!mutex)
	{
		return E_POINTER;
	}

	return mutex->ReleaseSync(FRAME_POOL_MUTEX_KEY);
}

HRESULT CaptureFramePool::CheckCopyCompleted(ID3D11DeviceContext& context, std::int32_t slotId)
{
	// 슬롯에 제출한 GPU 복사 작업의 완료 여부를 조회한다.
	if (slotId < 0 || slotId >= static_cast<std::int32_t>(SlotCount))
	{
		return E_INVALIDARG;
	}

	ID3D11Query* query = m_resources[slotId].copyDoneQuery.Get();
	if (!query)
	{
		return E_POINTER;
	}

	return context.GetData(query, nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
}

bool CaptureFramePool::Publish(std::int32_t index)
{
    // 복사가 끝난 슬롯을 최신 프레임으로 공개
    std::lock_guard<std::mutex> lock(m_mutex);

    if (!m_open ||
        index < 0 ||
        index >= static_cast<std::int32_t>(SlotCount) ||
        !m_slots[index].busy)
    {
        return false;
    }

    // 새 프레임 정보 업데이트

    // 슬롯 상태 업데이트
    Slot& slot = m_slots[index];
    slot.frameId = ++m_frameId;
    slot.busy = false;

    // 복사가 완료된 최신 프레임의 인덱스 업데이트
    m_latest = index;

    return true;
}

FrameLease CaptureFramePool::AcquireLatestLease()
{
	// 최신 슬롯에 대한 사용권 하나를 발급

	// 소비자가 최신 프레임을 획득하면 FrameLease를 받는다.
	// 이 객체가 살아 있는 동안에는 다음 두 가지가 유지됩니다.
	// 1) 텍스처의 COM 참조를 유지해서 텍스처 객체가 해제되지 않도록 한다.
	// 2) 해당 슬롯의 사용 횟수를 유지해서 생산자가 그 슬롯에 다른 프레임을 덮어쓰지 못하게 한다.

    std::lock_guard<std::mutex> lock(m_mutex);

    if (!m_open || m_latest < 0)
    {
        return {};
    }

	// 풀에서 최신 인덱스 슬롯에 텍스처가 있는지 확인.
    ID3D11Texture2D* texture = m_resources[m_latest].texture.Get();
    if (!texture)
    {
        return {};
    }

    for (LeaseRecord& entry : m_leases)
    {
        if (entry.leaseId != 0)
        {
			// 0이 아니면 비어있는 기록이 아니므로 다음 비어있는 기록을 찾으러 간다.
            continue;
        }

        // 기록과 텍스처 참조를 함께 확보한 뒤 RAII 객체에 인계한다.
        entry = { m_latest, m_slots[m_latest].frameId, m_generation, ++m_nextLeaseId };
       
		// 해당 슬롯의 레퍼런스 카운트와 리스 카운트 증가.
		++m_slots[m_latest].references;
        ++m_leaseCount;
        
		// 텍스처가 해제되지 않도록 참조 추가
		texture->AddRef();

        return FrameLease(*this, texture, entry.slotId, entry.frameId, entry.generation, entry.leaseId);
    }

    return {};
}

HANDLE CaptureFramePool::GetSharedHandle(std::size_t index) const noexcept
{
	// 지정한 슬롯의 NT 공유 텍스처 핸들을 소유권 이전 없이 반환한다.
	if (index >= SlotCount)
	{
		return nullptr;
	}

	return m_resources[index].sharedHandle.Get();
}

bool CaptureFramePool::ReleaseLease(const FrameLease& lease)
{
	// 발급 기록을 확인하고 사용권 하나를 회수.
    // 사용권과 텍스처를 검증한 뒤 참조를 해제하고 사용권 기록을 반납한다.
    std::lock_guard<std::mutex> lock(m_mutex);

    if (lease.m_leaseId == 0 || lease.m_generation != m_generation)
    {
        return false;
    }

	// 레코드 정보를 생성 후 일치하는 것을 찾아 참조를 해제하고
	// 해당 리소스 슬롯의 참조 횟수도 내린다.
	// 해당 인덱스의 LeaseRecord 도 초기화 하여 다음 Acquire 에 재사용 할 수 있도록 한다.
    const LeaseRecord record = { lease.m_slotId, lease.m_frameId, lease.m_generation, lease.m_leaseId };
    for (LeaseRecord& entry : m_leases)
    {
        if (!(entry == record))
        {
            continue;
        }

        if (!lease.m_texture || lease.m_texture != m_resources[entry.slotId].texture.Get())
        {
            return false;
        }

        // 텍스처 참조를 해제한 뒤 슬롯 재사용과 종료 대기를 허용한다.
        lease.m_texture->Release();

        --m_slots[entry.slotId].references;

        entry = {};
        
        if (--m_leaseCount == 0)
        {
            m_drained.notify_all();
        }
        
        return true;
    }

    return false;
}
