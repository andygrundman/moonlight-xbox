#pragma once

#include <condition_variable>
#include <d3d11_4.h>
#include <deque>
#include <mutex>
#include <thread>
#include <wrl/client.h>

namespace moonlight_xbox_dx {

	struct DecodeFenceTiming {
		double cpuSubmitMs; // decodeStart -> fence signaled (copy, parse, ffmpeg submit, lock waits)
		double gpuMs;       // fence signaled -> GPU finished all prior work on the context
		bool exact;         // false if the fence had already passed when the waiter got to it
	};

	enum class FenceWaitResult {
		Completed,     // the frame finished decoding
		TimedOut,      // the GPU didn't finish in time (or the wait couldn't be set up)
		DeviceRemoved, // the D3D device was lost; the frame will never complete
	};

	// Asynchronous decode-completion timing for the shared D3D11 immediate context.
	// To obtain more accurate decode GPU timing, a lightweight thread blocks on each value
	// in order and records when it completed. Results can be collected later from any thread with Poll().
	class DecodeFenceTimer {
	  public:
		~DecodeFenceTimer() {
			Shutdown();
		}

		bool Init(ID3D11Device *device, ID3D11DeviceContext *context);
		void Shutdown();
		bool Active() const {
			return m_fence != nullptr;
		}

		// Decoder thread only, must be called with the D3D11 context lock held.
		// Returns the fence value which is used to gate rendering.
		UINT64 Signal(int64_t decodeStartQpc);

		// Render thread only, ensure value frame has been decoded. Waits at most timeoutMs.
		FenceWaitResult WaitForDecodeFenceValue(UINT64 value, DWORD timeoutMs);

		// Any thread. Returns finished timings, oldest first.
		bool Poll(DecodeFenceTiming *out);

	  private:
		struct Pending {
			UINT64 value;
			int64_t decodeStartQpc;
			int64_t signalQpc;
		};

		void WorkerMain();

		Microsoft::WRL::ComPtr<ID3D11DeviceContext4> m_ctx4;
		Microsoft::WRL::ComPtr<ID3D11Fence> m_fence;
		HANDLE m_event = nullptr;
		HANDLE m_renderEvent = nullptr;
		UINT64 m_nextValue = 0; // only touched under the D3D11 context lock

		std::mutex m_lock; // protects everything below
		std::condition_variable m_cv;
		std::deque<Pending> m_pending;
		std::deque<DecodeFenceTiming> m_results;
		bool m_stop = false;
		std::thread m_worker;

		static constexpr size_t kMaxQueued = 32;
	};

} // namespace moonlight_xbox_dx
