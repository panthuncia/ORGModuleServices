#pragma once

#include <cstdint>
#include <string_view>

// Named counters and gauges a module reports to its host's telemetry. The names are the host's to interpret; a module keeps
// the names its consumers already read.
namespace org::modules {

	class ITelemetryService {
	public:
		static constexpr std::string_view kId = "org.modules.telemetry";
		static constexpr uint32_t kVersion = 1;

		virtual ~ITelemetryService() = default;

		// The latest value wins.
		virtual void SetGauge(std::string_view name, int64_t value) = 0;
		// Accumulates.
		virtual void AddCounter(std::string_view name, int64_t delta) = 0;
		// Keeps the largest value written.
		virtual void MaxGauge(std::string_view name, int64_t value) = 0;
		// One sample of a distribution (a duration, a size).
		virtual void Record(std::string_view name, uint64_t value) = 0;
		// False when nothing is captured, so a module can skip work done only to report.
		virtual bool Enabled() const = 0;
	};

} // namespace org::modules
