#include "system/weather_alert_service.h"

#include "core/log.h"
#include "i18n/i18n_service.h"
#include "net/http_client.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <glib.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <limits>
#include <memory>
#include <nlohmann/json.hpp>
#include <numbers>
#include <random>
#include <utility>

namespace {

  constexpr Logger kLog("weather-alerts");
  constexpr std::size_t kMaxAlertIds = 64;
  constexpr double kAreaHalfExtentKm = 20.0;
  constexpr double kKmPerDegree = 111.32;
  constexpr auto kRefreshInterval = std::chrono::minutes(15);
  constexpr auto kInitialRetry = std::chrono::minutes(5);
  constexpr auto kMaxRetry = std::chrono::minutes(30);
  using Clock = std::chrono::system_clock;

  bool validId(std::string_view id) {
    if (id.size() != 36) {
      return false;
    }
    for (std::size_t i = 0; i < id.size(); ++i) {
      if (i == 8 || i == 13 || i == 18 || i == 23) {
        if (id[i] != '-') {
          return false;
        }
      } else if ((id[i] < '0' || id[i] > '9') && (id[i] < 'a' || id[i] > 'f')) {
        return false;
      }
    }
    return true;
  }

  bool successful(const HttpResponse& response) { return response.transportOk && response.status == 200; }

  std::optional<Clock::time_point> parseTime(const std::string& text) {
    const std::unique_ptr<GDateTime, decltype(&g_date_time_unref)> date{
        g_date_time_new_from_iso8601(text.c_str(), nullptr), g_date_time_unref
    };
    if (!date) {
      return std::nullopt;
    }
    return Clock::time_point{std::chrono::seconds{g_date_time_to_unix(date.get())}};
  }

  bool isCapElement(const xmlNode* node, const char* name) {
    return node != nullptr
        && node->type == XML_ELEMENT_NODE
        && node->ns != nullptr
        && xmlStrEqual(node->ns->href, reinterpret_cast<const xmlChar*>("urn:oasis:names:tc:emergency:cap:1.2")) != 0
        && xmlStrEqual(node->name, reinterpret_cast<const xmlChar*>(name)) != 0;
  }

  std::string childText(const xmlNode* parent, const char* name) {
    for (const xmlNode* node = parent->children; node != nullptr; node = node->next) {
      if (!isCapElement(node, name)) {
        continue;
      }
      xmlChar* content = xmlNodeGetContent(node);
      if (content == nullptr) {
        return {};
      }
      std::string result(reinterpret_cast<const char*>(content));
      xmlFree(content);
      return result;
    }
    return {};
  }

  WeatherAlertSeverity parseSeverity(std::string_view value) {
    if (value == "Extreme") {
      return WeatherAlertSeverity::Extreme;
    }
    if (value == "Severe") {
      return WeatherAlertSeverity::Severe;
    }
    if (value == "Moderate") {
      return WeatherAlertSeverity::Moderate;
    }
    if (value == "Minor") {
      return WeatherAlertSeverity::Minor;
    }
    return WeatherAlertSeverity::Unknown;
  }

  std::string_view primaryLanguage(std::string_view language) {
    return language.substr(0, language.find_first_of("-_"));
  }

  std::chrono::seconds jitter() {
    static std::mt19937 engine(std::random_device{}());
    return std::chrono::seconds(std::uniform_int_distribution<int>{0, 60}(engine));
  }

} // namespace

namespace weather_alerts {

  std::optional<std::vector<std::string>> parseIds(std::string_view body) {
    const auto ids = nlohmann::json::parse(body, nullptr, false);
    if (!ids.is_array() || ids.size() > kMaxAlertIds) {
      return std::nullopt;
    }
    std::vector<std::string> next;
    next.reserve(ids.size());
    for (const auto& value : ids) {
      if (!value.is_string() || !validId(value.get_ref<const std::string&>())) {
        return std::nullopt;
      }
      next.push_back(value.get<std::string>());
    }
    std::ranges::sort(next);
    next.erase(std::ranges::unique(next).begin(), next.end());
    return next;
  }

  std::optional<CapDocument> parseCap(std::string_view body, std::string_view language) {
    if (body.empty() || body.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
      return std::nullopt;
    }
    const std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> doc{
        xmlReadMemory(
            body.data(), static_cast<int>(body.size()), nullptr, nullptr,
            XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING
        ),
        xmlFreeDoc
    };
    if (!doc || doc->intSubset != nullptr || doc->extSubset != nullptr) {
      return std::nullopt;
    }
    const xmlNode* root = xmlDocGetRootElement(doc.get());
    if (!isCapElement(root, "alert")) {
      return std::nullopt;
    }
    const std::string status = childText(root, "status");
    const std::string scope = childText(root, "scope");
    const std::string type = childText(root, "msgType");
    if (status.empty() || scope.empty() || type.empty()) {
      return std::nullopt;
    }
    if (status != "Actual" || scope != "Public" || (type != "Alert" && type != "Update")) {
      return CapDocument{};
    }

    const xmlNode* selected = nullptr;
    int bestLanguage = -1;
    for (const xmlNode* info = root->children; info != nullptr; info = info->next) {
      if (!isCapElement(info, "info")) {
        continue;
      }
      bool meteorological = false;
      for (const xmlNode* node = info->children; node != nullptr; node = node->next) {
        if (isCapElement(node, "category")
            && xmlStrEqual(
                   node->children != nullptr ? node->children->content : nullptr,
                   reinterpret_cast<const xmlChar*>("Met")
               ) != 0) {
          meteorological = true;
          break;
        }
      }
      if (!meteorological) {
        continue;
      }
      const std::string candidate = childText(info, "language");
      const int rank = primaryLanguage(candidate) == primaryLanguage(language) ? 2
          : (candidate.empty() || primaryLanguage(candidate) == "en")          ? 1
                                                                               : 0;
      if (rank > bestLanguage) {
        selected = info;
        bestLanguage = rank;
      }
    }
    if (selected == nullptr) {
      return CapDocument{};
    }
    WeatherAlert alert;
    alert.headline = childText(selected, "headline");
    if (alert.headline.empty()) {
      alert.headline = childText(selected, "event");
    }
    alert.description = childText(selected, "description");
    alert.instruction = childText(selected, "instruction");
    alert.issuer = childText(selected, "senderName");
    if (alert.issuer.empty()) {
      alert.issuer = childText(root, "sender");
    }
    alert.severity = parseSeverity(childText(selected, "severity"));
    const auto start = parseTime(childText(selected, "onset"));
    const auto effective = parseTime(childText(selected, "effective"));
    const auto sent = parseTime(childText(root, "sent"));
    const auto startsAt = start ? start : effective ? effective : sent;
    const std::string expiry = childText(selected, "expires");
    alert.expiresAt = parseTime(expiry);
    if (!startsAt || (!expiry.empty() && !alert.expiresAt) || alert.headline.empty() || alert.issuer.empty()) {
      return std::nullopt;
    }
    alert.startsAt = *startsAt;
    if (alert.expiresAt && *alert.expiresAt <= alert.startsAt) {
      return std::nullopt;
    }
    return CapDocument{.warning = std::move(alert)};
  }

} // namespace weather_alerts

WeatherAlertService::WeatherAlertService(HttpClient& httpClient, std::function<void()> changed)
    : m_httpClient(httpClient), m_changed(std::move(changed)) {}

void WeatherAlertService::setContext(bool enabled, bool online, std::optional<WeatherCoordinates> coordinates) {
  const std::string language(i18n::Service::instance().language());
  if (m_enabled == enabled && m_online == online && m_coordinates == coordinates && m_language == language) {
    return;
  }
  m_enabled = enabled;
  m_online = online;
  m_coordinates = coordinates;
  m_language = language;
  ++m_requestSerial;
  m_fetching = false;
  m_ids.clear();
  m_details.clear();
  m_alerts.clear();
  m_retryDelay = kInitialRetry;
  m_nextPollAt = Clock::now();
  m_status = !enabled           ? WeatherAlertStatus::Disabled
      : (online && coordinates) ? WeatherAlertStatus::Loading
                                : WeatherAlertStatus::Unavailable;
  ++m_revision;
  m_changed();
}

int WeatherAlertService::pollTimeoutMs() const {
  if (!m_enabled || !m_online || !m_coordinates) {
    return -1;
  }
  auto next = m_fetching ? Clock::time_point::max() : m_nextPollAt;
  for (const auto& alert : m_alerts) {
    if (alert.expiresAt) {
      next = std::min(next, *alert.expiresAt);
    }
  }
  if (next == Clock::time_point::max()) {
    return -1;
  }
  const auto now = Clock::now();
  if (next <= now) {
    return 0;
  }
  return static_cast<int>(
      std::min(std::chrono::ceil<std::chrono::milliseconds>(next - now), std::chrono::milliseconds{2'147'483'647})
          .count()
  );
}

void WeatherAlertService::tick() {
  if (!m_enabled || !m_online || !m_coordinates) {
    return;
  }
  const auto now = Clock::now();
  if (std::erase_if(m_alerts, [now](const WeatherAlert& alert) { return alert.expiresAt && *alert.expiresAt <= now; })
      != 0) {
    ++m_revision;
    m_changed();
  }
  if (!m_fetching && now >= m_nextPollAt) {
    startQuery();
  }
}

void WeatherAlertService::startQuery() {
  const auto [latitude, longitude] = *m_coordinates;
  const double latitudeExtent = kAreaHalfExtentKm / kKmPerDegree;
  const double longitudeExtent = latitudeExtent / std::max(0.05, std::cos(latitude * std::numbers::pi / 180.0));
  const auto url = std::format(
      "{}/alert/area?min_lat={:.4f}&max_lat={:.4f}&min_lon={:.4f}&max_lon={:.4f}", providerUrl,
      std::max(-90.0, latitude - latitudeExtent), std::min(90.0, latitude + latitudeExtent),
      std::max(-180.0, longitude - longitudeExtent), std::min(180.0, longitude + longitudeExtent)
  );
  m_fetching = true;
  const auto serial = ++m_requestSerial;
  m_httpClient.request(HttpRequest{.url = url, .followRedirects = true}, [this, serial](const HttpResponse& response) {
    if (serial != m_requestSerial) {
      return;
    }
    if (!successful(response)) {
      finish(false);
      return;
    }
    auto ids = weather_alerts::parseIds(response.body);
    if (!ids) {
      finish(false);
      return;
    }
    m_ids = std::move(*ids);
    std::erase_if(m_details, [this](const auto& entry) { return !std::ranges::binary_search(m_ids, entry.first); });
    if (std::ranges::any_of(m_ids, [this](const std::string& id) { return !m_details.contains(id); })) {
      setStatus(WeatherAlertStatus::Loading);
    }
    publishAlerts();
    fetchNext(serial);
  });
}

void WeatherAlertService::fetchNext(std::uint64_t serial) {
  const auto next = std::ranges::find_if(m_ids, [this](const std::string& id) { return !m_details.contains(id); });
  if (next == m_ids.end()) {
    finish(true);
    return;
  }
  const std::string& id = *next;
  m_httpClient.request(
      HttpRequest{.url = std::format("{}/alert/{}", providerUrl, id), .followRedirects = true},
      [this, serial, id](const HttpResponse& response) {
        if (serial != m_requestSerial) {
          return;
        }
        if (!successful(response)) {
          finish(false);
          return;
        }
        auto parsed = weather_alerts::parseCap(response.body, m_language);
        if (!parsed) {
          finish(false);
          return;
        }
        m_details.emplace(id, std::move(parsed->warning));
        fetchNext(serial);
      }
  );
}

void WeatherAlertService::finish(bool success) {
  m_fetching = false;
  if (success) {
    m_retryDelay = kInitialRetry;
    m_nextPollAt = Clock::now() + kRefreshInterval + jitter();
    setStatus(WeatherAlertStatus::Ready);
  } else {
    kLog.warn("weather warning request failed");
    m_nextPollAt = Clock::now() + m_retryDelay + jitter();
    m_retryDelay = std::min(m_retryDelay * 2, kMaxRetry);
    setStatus(WeatherAlertStatus::Unavailable);
  }
  publishAlerts();
}

void WeatherAlertService::publishAlerts() {
  std::vector<WeatherAlert> next;
  const auto now = Clock::now();
  for (const auto& id : m_ids) {
    const auto found = m_details.find(id);
    if (found != m_details.end() && found->second && (!found->second->expiresAt || *found->second->expiresAt > now)) {
      next.push_back(*found->second);
    }
  }
  std::ranges::stable_sort(next, [](const WeatherAlert& a, const WeatherAlert& b) {
    return a.severity == b.severity ? a.startsAt < b.startsAt : a.severity > b.severity;
  });
  if (next != m_alerts) {
    m_alerts = std::move(next);
    ++m_revision;
    m_changed();
  }
}

void WeatherAlertService::setStatus(WeatherAlertStatus status) {
  if (m_status != status) {
    m_status = status;
    ++m_revision;
    m_changed();
  }
}
