#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

class HttpClient;

struct WeatherCoordinates {
  double latitude = 0.0;
  double longitude = 0.0;

  bool operator==(const WeatherCoordinates&) const = default;
};

enum class WeatherAlertSeverity : std::uint8_t { Unknown, Minor, Moderate, Severe, Extreme };

struct WeatherAlert {
  std::string headline;
  std::string description;
  std::string instruction;
  std::string issuer;
  WeatherAlertSeverity severity = WeatherAlertSeverity::Unknown;
  std::chrono::system_clock::time_point startsAt;
  std::optional<std::chrono::system_clock::time_point> expiresAt;

  bool operator==(const WeatherAlert&) const = default;
};

enum class WeatherAlertStatus : std::uint8_t { Disabled, Loading, Ready, Unavailable };

namespace weather_alerts {
  struct CapDocument {
    std::optional<WeatherAlert> warning;
  };

  std::optional<std::vector<std::string>> parseIds(std::string_view body);
  std::optional<CapDocument> parseCap(std::string_view body, std::string_view language);
} // namespace weather_alerts

class WeatherAlertService {
public:
  WeatherAlertService(HttpClient& httpClient, std::function<void()> changed);

  static constexpr std::string_view providerUrl = "https://alerts.adminforge.de";

  void setContext(bool enabled, bool online, std::optional<WeatherCoordinates> coordinates);
  int pollTimeoutMs() const;
  void tick();

  WeatherAlertStatus status() const noexcept { return m_status; }
  const std::vector<WeatherAlert>& alerts() const noexcept { return m_alerts; }
  std::uint64_t revision() const noexcept { return m_revision; }

private:
  void startQuery();
  void fetchNext(std::uint64_t serial);
  void finish(bool success);
  void publishAlerts();
  void setStatus(WeatherAlertStatus status);

  HttpClient& m_httpClient;
  std::function<void()> m_changed;
  std::optional<WeatherCoordinates> m_coordinates;
  std::string m_language;
  bool m_enabled = false;
  bool m_online = false;
  bool m_fetching = false;
  WeatherAlertStatus m_status = WeatherAlertStatus::Disabled;
  std::chrono::system_clock::time_point m_nextPollAt;
  std::chrono::minutes m_retryDelay{5};
  std::uint64_t m_requestSerial = 0;
  std::uint64_t m_revision = 0;
  std::vector<std::string> m_ids;
  std::unordered_map<std::string, std::optional<WeatherAlert>> m_details;
  std::vector<WeatherAlert> m_alerts;
};
