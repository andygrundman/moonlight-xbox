#include "pch.h"
#include "DecodeFenceTimer.h"
#include "Utils.hpp"

using Microsoft::WRL::ComPtr;

namespace moonlight_xbox_dx {

	bool DecodeFenceTimer::Init(ID3D11Device *device, ID3D11DeviceContext *context) {
		Shutdown(); // Init can be called again for a new stream

		ComPtr<ID3D11Device5> dev5;
		HRESULT hr;
		if (FAILED(hr = device->QueryInterface(IID_PPV_ARGS(&dev5))) ||
		    FAILED(hr = context->QueryInterface(IID_PPV_ARGS(&m_ctx4))) ||
		    FAILED(hr = dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)))) {
			Utils::Logf("DecodeFenceTimer: not available (0x%08x)\n", hr);
			m_ctx4.Reset();
			m_fence.Reset();
			return false;
		}

		m_event = CreateEventEx(nullptr, nullptr, 0 /* auto-reset */, EVENT_ALL_ACCESS);
		if (!m_event) {
			Utils::Logf("DecodeFenceTimer: CreateEventEx failed (%d)\n", GetLastError());
			m_ctx4.Reset();
			m_fence.Reset();
			return false;
		}

		m_renderEvent = CreateEventEx(nullptr, nullptr, 0 /* auto-reset */, EVENT_ALL_ACCESS);
		if (!m_renderEvent) {
			Utils::Logf("DecodeFenceTimer: CreateEventEx failed (%d)\n", GetLastError());
            CloseHandle(m_event);
            m_event = nullptr;
			m_ctx4.Reset();
			m_fence.Reset();
			return false;
		}

		m_nextValue = 0;
		m_stop = false;
		m_worker = std::thread(&DecodeFenceTimer::WorkerMain, this);
		Utils::Log("DecodeFenceTimer: active\n");
		return true;
	}

	void DecodeFenceTimer::Shutdown() {
		if (m_worker.joinable()) {
			{
				std::lock_guard<std::mutex> g(m_lock);
				m_stop = true;
			}
			m_cv.notify_one();
			SetEvent(m_event); // break out of a WaitForSingleObject in progress
			m_worker.join();
		}
		if (m_event) {
			CloseHandle(m_event);
			m_event = nullptr;
		}
        if (m_renderEvent) {
			CloseHandle(m_renderEvent);
			m_renderEvent = nullptr;
		}
		m_fence.Reset();
		m_ctx4.Reset();
		m_pending.clear();
		m_results.clear();
	}

    // Must be called with FFMpegDecoder::Lock() held
	UINT64 DecodeFenceTimer::Signal(int64_t decodeStartQpc) {
		if (!m_fence) return 0;

		const UINT64 value = ++m_nextValue;
		if (FAILED(m_ctx4->Signal(m_fence.Get(), value))) {
			return 0;
		}
		// Without a flush the signal can sit in the command buffer until the render thread's
		// next Present, and gpuMs would include that delay rather than the decode.
		m_ctx4->Flush();
		const int64_t signalQpc = QpcNow();

		{
			std::lock_guard<std::mutex> g(m_lock);
			if (m_pending.size() >= kMaxQueued) {
				m_pending.pop_front(); // waiter fell behind, drop the oldest
			}
			m_pending.push_back({value, decodeStartQpc, signalQpc});
		}
		m_cv.notify_one();
		return value;
	}

	// Called by render thread to wait for GPU to finish decoding the frame.
	// The caller holds the decoder lock, so this must never block indefinitely: a GPU hang
	// would otherwise also stall the decoder thread until the device is removed.
	FenceWaitResult DecodeFenceTimer::WaitForDecodeFenceValue(UINT64 value, DWORD timeoutMs) {
		// GetCompletedValue() returns UINT64_MAX once the device has been removed
		UINT64 completedValue = m_fence->GetCompletedValue();
		if (completedValue == UINT64_MAX) {
			return FenceWaitResult::DeviceRemoved;
		}
		if (completedValue >= value) {
			return FenceWaitResult::Completed;
		}

		if (FAILED(m_fence->SetEventOnCompletion(value, m_renderEvent))) {
			Utils::Logf("WaitForDecodeFenceValue: SetEventOnCompletion(%llu) failed\n", value);
			return FenceWaitResult::TimedOut;
		}

		const ULONGLONG deadline = GetTickCount64() + timeoutMs;
		for (;;) {
			const ULONGLONG now = GetTickCount64();
			const DWORD remaining = now >= deadline ? 0 : static_cast<DWORD>(deadline - now);
			WaitForSingleObject(m_renderEvent, remaining);

			// Always re-check the fence: the auto-reset event may still be signaled from an
			// earlier wait that timed out, so a wakeup alone doesn't mean this value completed.
			completedValue = m_fence->GetCompletedValue();
			if (completedValue == UINT64_MAX) {
				return FenceWaitResult::DeviceRemoved;
			}
			if (completedValue >= value) {
				return FenceWaitResult::Completed;
			}
			if (GetTickCount64() >= deadline) {
				Utils::Logf("WaitForDecodeFenceValue: timed out after %lu ms waiting for %llu (completed %llu)\n",
				            timeoutMs, value, completedValue);
				return FenceWaitResult::TimedOut;
			}
		}
	}

	void DecodeFenceTimer::WorkerMain() {
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

		for (;;) {
			Pending p;
			{
				std::unique_lock<std::mutex> g(m_lock);
				m_cv.wait(g, [&] { return m_stop || !m_pending.empty(); });
				if (m_stop) return;
				p = m_pending.front();
				m_pending.pop_front();
			}

			// Fence values complete in order, so waiting on them one at a time in order is enough.
			bool exact = true;
			if (m_fence->GetCompletedValue() >= p.value) {
				// Already done before we got here (e.g. we were waiting on the previous frame).
				exact = false;
			} else {
				if (FAILED(m_fence->SetEventOnCompletion(p.value, m_event))) {
					continue;
				}
				for (;;) {
					WaitForSingleObject(m_event, 100);
					// UINT64_MAX on device removed, which also ends the wait
					if (m_fence->GetCompletedValue() >= p.value) break;

					std::lock_guard<std::mutex> g(m_lock);
					if (m_stop) return;
					// Timeout (slow/stuck GPU) or a stray wake from Shutdown's SetEvent: keep waiting
				}
			}
			const int64_t doneQpc = QpcNow();

			DecodeFenceTiming t;
			t.cpuSubmitMs = QpcToMs(p.signalQpc - p.decodeStartQpc);
			t.gpuMs = QpcToMs(doneQpc - p.signalQpc);
			t.exact = exact;

			std::lock_guard<std::mutex> g(m_lock);
			if (m_results.size() >= kMaxQueued) {
				m_results.pop_front(); // nobody is polling, keep only recent results
			}
			m_results.push_back(t);
		}
	}

	bool DecodeFenceTimer::Poll(DecodeFenceTiming *out) {
		std::lock_guard<std::mutex> g(m_lock);
		if (m_results.empty()) return false;
		*out = m_results.front();
		m_results.pop_front();
		return true;
	}

} // namespace moonlight_xbox_dx
