#pragma once

#include "pch.h"
#include "Utils.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

namespace moonlight_xbox_dx {
	namespace Utils {
		// Writes the log to disk in Dev Mode, on its own thread so that Log() callers (decoder,
		// pacer, audio, render) never block on file I/O. Log() only appends to an in-memory queue.
		class LogFileWriter {
		  public:
			// Returns the writer, or nullptr when not in Dev Mode.
			// The writer is intentionally leaked: its thread runs until the process exits.
			static LogFileWriter *Get() {
				static LogFileWriter *instance = []() -> LogFileWriter * {
					try {
						if (ShowDevTools()) {
							return new LogFileWriter();
						}
					} catch (...) {
					}
					return nullptr;
				}();
				return instance;
			}

			void Enqueue(std::string &&line) {
				{
					std::lock_guard<std::mutex> lk(m_mutex);
					if (m_pending.size() >= MAX_PENDING_LINES) {
						// The writer has fallen far behind (or the file failed to open);
						// drop rather than grow without bound.
						m_dropped++;
						return;
					}
					m_pending.push_back(std::move(line));
				}
				m_cv.notify_one();
			}

		  private:
			static constexpr const wchar_t *LOG_FILE_NAME = L"moonlight.log";
			static constexpr const wchar_t *LOG_FILE_PREV_NAME = L"moonlight-prev.log";
			static constexpr size_t MAX_PENDING_LINES = 10000;

			LogFileWriter() {
				std::thread(&LogFileWriter::Run, this).detach();
			}

			static std::string GetDeviceModelName(GAMING_DEVICE_DEVICE_ID deviceId) {
				switch (deviceId) {
				case GAMING_DEVICE_DEVICE_ID_NONE:
					return "Not an Xbox";
				case GAMING_DEVICE_DEVICE_ID_XBOX_ONE:
					return "Xbox One";
				case GAMING_DEVICE_DEVICE_ID_XBOX_ONE_S:
					return "Xbox One S";
				case GAMING_DEVICE_DEVICE_ID_XBOX_ONE_X:
					return "Xbox One X";
				case GAMING_DEVICE_DEVICE_ID_XBOX_ONE_X_DEVKIT:
					return "Xbox One X Devkit";
				case GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_S:
					return "Xbox Series S";
				case GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_X:
					return "Xbox Series X";
				case GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_X_DEVKIT:
					return "Xbox Series X Devkit";
				default: {
					// A model newer than this list; log the raw ID so it can be added
					char buf[32];
					snprintf(buf, sizeof(buf), "Unknown Xbox 0x%08X", static_cast<unsigned>(deviceId));
					return buf;
				}
				}
			}

			// e.g. "Moonlight UWP 1.19.0.0 Release on Xbox One X, 10.0.26100.9691"
			static std::string GetBuildInfo() {
				using namespace Windows::ApplicationModel;
				auto package = Package::Current;
				auto version = package->Id->Version;
#ifdef _DEBUG
				const char *config = "Debug";
#else
				const char *config = "Release";
#endif

				GAMING_DEVICE_MODEL_INFORMATION info;
				GAMING_DEVICE_DEVICE_ID deviceId = GAMING_DEVICE_DEVICE_ID_NONE;
				if (SUCCEEDED(GetGamingDeviceModelInformation(&info))) {
					deviceId = info.deviceId;
				}

				auto versionInfo = Windows::System::Profile::AnalyticsInfo::VersionInfo;
				const unsigned long long raw = _wcstoui64(versionInfo->DeviceFamilyVersion->Data(), nullptr, 10);

				char buf[256];
				snprintf(buf, sizeof(buf), " %u.%u.%u.%u %s on %s, %llu.%llu.%llu.%llu",
				         (unsigned)version.Major, (unsigned)version.Minor,
				         (unsigned)version.Build, (unsigned)version.Revision,
				         config,
				         GetDeviceModelName(deviceId).c_str(),
				         (raw >> 48) & 0xFFFF, (raw >> 32) & 0xFFFF, (raw >> 16) & 0xFFFF, raw & 0xFFFF);

				return WideToNarrowString(package->DisplayName->Data()) + buf;
			}

			static FILE *OpenLogFile() {
				using namespace std::chrono;
				try {
					std::wstring dir(Windows::Storage::ApplicationData::Current->LocalFolder->Path->Data());
					std::wstring path = dir + L"\\" + LOG_FILE_NAME;
					std::wstring prevPath = dir + L"\\" + LOG_FILE_PREV_NAME;

					// Keep the log from the previous run around, e.g. to diagnose a crash
					MoveFileExW(path.c_str(), prevPath.c_str(), MOVEFILE_REPLACE_EXISTING);

					FILE *file = nullptr;
					if (_wfopen_s(&file, path.c_str(), L"wb") != 0 || file == nullptr) {
						OutputDebugString((L"Failed to open log file " + path + L"\n").c_str());
						return nullptr;
					}

					auto now = system_clock::to_time_t(system_clock::now());
					std::tm local_tm{};
					localtime_s(&local_tm, &now);
					char header[64];
					strftime(header, sizeof(header), "Log started %Y-%m-%d %H:%M:%S: ", &local_tm);
					fputs(header, file);
					try {
						fputs(GetBuildInfo().c_str(), file);
					} catch (...) {
						fputs("<build info unavailable>", file);
					}
					fputs("\n", file);
					fflush(file);

					OutputDebugString((L"Writing log to " + path + L"\n").c_str());
					return file;
				} catch (...) {
					return nullptr;
				}
			}

			void Run() {
				FILE *file = OpenLogFile();
				std::deque<std::string> batch;
				for (;;) {
					size_t dropped;
					{
						std::unique_lock<std::mutex> lk(m_mutex);
						m_cv.wait(lk, [this] { return !m_pending.empty() || m_dropped != 0; });
						batch.swap(m_pending);
						dropped = m_dropped;
						m_dropped = 0;
					}

					if (file != nullptr) {
						for (const auto &line : batch) {
							fwrite(line.data(), 1, line.size(), file);
						}
						if (dropped != 0) {
							fprintf(file, "<%zu log lines dropped>\n", dropped);
						}
						// One flush per batch keeps the file current for crash diagnosis
						// without a syscall per line when logging is busy.
						fflush(file);
					}
					batch.clear();
				}
			}

			std::mutex m_mutex;
			std::condition_variable m_cv;
			std::deque<std::string> m_pending;
			size_t m_dropped = 0;
		};
	} // namespace Utils
} // namespace moonlight_xbox_dx
