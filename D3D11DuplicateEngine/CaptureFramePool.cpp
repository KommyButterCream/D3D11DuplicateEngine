#include "pch.h"
#include "CaptureFramePool.h"

#include <array>   // for std::array
#include <mutex>   // for std::mutex, std::lock_guard
#include <utility> // for std::move

using Microsoft::WRL::ComPtr;

HRESULT CaptureFramePool::CreateResources(ID3D11Device& device, UINT width, UINT height)
{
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
	std::lock_guard lock(m_mutex);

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
		frameSlot.frameInfo = {};
	}

	return S_OK;
}

CapturedFrameHandle CaptureFramePool::AcquireFrame()
{
	const Lease lease = Acquire();
	if (lease.leaseId == 0)
	{
		return {};
	}

	ID3D11Texture2D* texture = m_resources[lease.slotId].texture.Get();
	if (!texture)
	{
		Release(lease, [](int) {return true; });
		return {};
	}

	texture->AddRef();

	return { texture, lease.slotId, lease.frameId, lease.generation, lease.leaseId };
}

bool CaptureFramePool::ReleaseFrame(CapturedFrameHandle& handle)
{
	if (!handle.texture && handle.leaseId == 0)
	{
		handle = {};
		return true;
	}

	const Lease lease = { handle.slotId, handle.frameId, handle.generation, handle.leaseId };

	const bool released = Release(lease, [this, &handle](int slotId)
		{
			if (!handle.texture || handle.texture != m_resources[slotId].texture.Get())
			{
				return false;
			}

			handle.texture->Release();
			return true;
		});

	handle = {};
	return released;
}

HRESULT CaptureFramePool::CheckCopyCompleted(ID3D11DeviceContext& context, int slotId)
{
	if (slotId < 0 || slotId >= static_cast<int>(SlotCount))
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

HRESULT CaptureFramePool::SubmitCopy(ID3D11DeviceContext& context, int slotId, ID3D11Texture2D& source)
{
	if (slotId < 0 || slotId >= static_cast<int>(SlotCount))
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

HRESULT CaptureFramePool::AcquireSlotMutex(int slotId, DWORD timeoutMs)
{
	if (slotId < 0 || slotId >= static_cast<int>(SlotCount))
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

HRESULT CaptureFramePool::ReleaseSlotMutex(int slotId)
{
	if (slotId < 0 || slotId >= static_cast<int>(SlotCount))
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