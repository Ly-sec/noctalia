#include "system/weather_alert_service.h"
#include "tests/test_check.h"

#include <chrono>
#include <format>
#include <string>
#include <string_view>

namespace {

  std::string makeCap(std::string_view infos, std::string_view status = "Actual", std::string_view type = "Alert") {
    return std::format(
        R"(<alert xmlns="urn:oasis:names:tc:emergency:cap:1.2">
          <identifier>test-id</identifier><sender>weather@example.test</sender>
          <sent>2026-12-11T12:39:00+01:00</sent><status>{}</status><msgType>{}</msgType><scope>Public</scope>
          {}
        </alert>)",
        status, type, infos
    );
  }

  std::string makeInfo(
      std::string_view language, std::string_view headline, std::string_view category = "Met",
      std::string_view expiry = "2026-12-12T10:00:00+01:00"
  ) {
    return std::format(
        R"(<info><language>{}</language><category>{}</category><event>Frost</event>
           <severity>Minor</severity><onset>2026-12-11T22:00:00+01:00</onset><expires>{}</expires>
           <senderName>Test weather authority</senderName><headline>{}</headline>
           <description>Frost &amp; ice.</description><instruction>Use caution.</instruction>
           <area><areaDesc>Example</areaDesc><polygon>0,0 1,0 1,1 0,0</polygon></area></info>)",
        language, category, expiry, headline
    );
  }

} // namespace

int main() {
  using namespace std::chrono;
  using weather_alerts::parseCap;
  using weather_alerts::parseIds;

  const auto ids = parseIds(R"(["6bfc8bb8-8ec1-44ba-bdd0-d3a5f27d8784","6bfc8bb8-8ec1-44ba-bdd0-d3a5f27d8784"])");
  TEST_CHECK(ids && ids->size() == 1);
  TEST_CHECK(parseIds("[]")->empty());
  TEST_CHECK(!parseIds("{}"));
  TEST_CHECK(!parseIds(R"(["not-a-uuid"])"));
  TEST_CHECK(!parseIds(R"([1])"));
  TEST_CHECK(!parseIds("["));

  const auto cap = makeCap(makeInfo("de-DE", "Frostwarnung") + makeInfo("en", "Frost warning"));
  const auto english = parseCap(cap, "en");
  TEST_CHECK(english && english->warning);
  const auto& warning = *english->warning;
  TEST_CHECK(warning.headline == "Frost warning");
  TEST_CHECK(warning.description == "Frost & ice.");
  TEST_CHECK(warning.instruction == "Use caution.");
  TEST_CHECK(warning.issuer == "Test weather authority");
  TEST_CHECK(warning.severity == WeatherAlertSeverity::Minor);
  TEST_CHECK(warning.startsAt == sys_days{year{2026} / 12 / 11} + hours{21});
  TEST_CHECK(warning.expiresAt == sys_days{year{2026} / 12 / 12} + hours{9});

  const auto german = parseCap(cap, "de");
  TEST_CHECK(german && german->warning && german->warning->headline == "Frostwarnung");

  const auto exercise = parseCap(makeCap(makeInfo("en", "Test alert"), "Test"), "en");
  TEST_CHECK(exercise && !exercise->warning);
  const auto cancel = parseCap(makeCap(makeInfo("en", "Cancelled"), "Actual", "Cancel"), "en");
  TEST_CHECK(cancel && !cancel->warning);
  const auto nonWeather = parseCap(makeCap(makeInfo("en", "Fire", "Fire")), "en");
  TEST_CHECK(nonWeather && !nonWeather->warning);
  TEST_CHECK(!parseCap(makeCap(makeInfo("en", "Invalid", "Met", "bad-date")), "en"));
  TEST_CHECK(!parseCap("<alert/>", "en"));
  TEST_CHECK(!parseCap("<alert", "en"));
  return 0;
}
