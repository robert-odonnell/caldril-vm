#include <doctest.h>

#include <string>

#include "tools/host/json.h"

namespace caldril::host {

TEST_CASE("A protocol message reads back as the values it carries") {
  const auto message = Json::parse(
      R"({"seq":3,"type":"request","command":"setBreakpoints",)"
      R"("arguments":{"source":{"path":"D:\\work\\app.caldril"},)"
      R"("breakpoints":[{"line":12},{"line":40}],"verified":true,"nothing":null}})");
  REQUIRE(message.has_value());
  CHECK(message->kind() == Json::Kind::Object);
  CHECK(message->operator[]("seq").asInteger() == 3);
  CHECK(message->operator[]("command").asString() == "setBreakpoints");

  const auto& arguments = message->operator[]("arguments");
  CHECK(arguments["source"]["path"].asString() == "D:\\work\\app.caldril");
  CHECK(arguments["verified"].asBool());
  CHECK(arguments["nothing"].isNull());
  REQUIRE(arguments["breakpoints"].asArray().size() == 2);
  CHECK(arguments["breakpoints"].asArray()[1]["line"].asInteger() == 40);

  // An absent member answers as null rather than failing, since a client may
  // omit anything optional.
  CHECK(message->operator[]("absent").isNull());
  CHECK(message->operator[]("absent").asInteger(7) == 7);
  CHECK_FALSE(message->has("absent"));
  CHECK(message->has("seq"));
}

TEST_CASE("A message is written as compact text, with strings escaped") {
  auto body = Json::object();
  body.set("path", std::string("C:\\caldril\\main.caldril"));
  body.set("line", static_cast<int64_t>(12));
  body.set("verified", true);
  body.set("message", std::string("first\nsecond\t\"quoted\""));
  auto lines = Json::array();
  lines.push(Json::integer(1));
  lines.push(Json::integer(2));
  body.set("lines", std::move(lines));

  const auto text = body.text();
  CHECK(text.find(R"("path":"C:\\caldril\\main.caldril")") != std::string::npos);
  CHECK(text.find(R"("line":12)") != std::string::npos);
  CHECK(text.find(R"("verified":true)") != std::string::npos);
  CHECK(text.find(R"(first\nsecond\t\"quoted\")") != std::string::npos);
  CHECK(text.find(R"("lines":[1,2])") != std::string::npos);
  // No whitespace between tokens: the framing counts bytes.
  CHECK(text.find(", ") == std::string::npos);

  // What was written reads back the same.
  const auto again = Json::parse(text);
  REQUIRE(again.has_value());
  CHECK(again->operator[]("message").asString() == "first\nsecond\t\"quoted\"");
  CHECK(again->operator[]("line").asInteger() == 12);
}

TEST_CASE("Numbers keep their integer shape") {
  CHECK(Json::integer(0).text() == "0");
  CHECK(Json::integer(-42).text() == "-42");
  CHECK(Json::integer(4294967296).text() == "4294967296");
  CHECK(Json::parse("-17")->asInteger() == -17);
  CHECK(Json::parse("1e3")->asNumber() == doctest::Approx(1000.0));
  CHECK(Json::parse("0.5")->asNumber() == doctest::Approx(0.5));
  // A fractional value keeps its point rather than being truncated in text.
  CHECK(Json::number(0.5).text() != "0");
}

TEST_CASE("An escape sequence becomes the character it names") {
  const auto value = Json::parse(R"("tab\there\u0041\u00e9\/slash")");
  REQUIRE(value.has_value());
  CHECK(value->asString() == "tab\there\x41\xc3\xa9/slash");
}

TEST_CASE("Text that is not one JSON value is refused") {
  CHECK_FALSE(Json::parse("").has_value());
  CHECK_FALSE(Json::parse("{").has_value());
  CHECK_FALSE(Json::parse(R"({"a":})").has_value());
  CHECK_FALSE(Json::parse(R"({"a" 1})").has_value());
  CHECK_FALSE(Json::parse("[1,]").has_value());
  CHECK_FALSE(Json::parse(R"("unterminated)").has_value());
  CHECK_FALSE(Json::parse("tru").has_value());
  CHECK_FALSE(Json::parse("{} {}").has_value());
  CHECK_FALSE(Json::parse("1.2.3").has_value());
  CHECK_FALSE(Json::parse(R"("\q")").has_value());
  // Whitespace around one value is fine.
  CHECK(Json::parse("  { \"a\" : [ true ] }  ").has_value());
}

TEST_CASE("Reading a value of another kind answers with the fallback") {
  const auto value = Json::parse(R"({"text":"x","flag":false,"count":2})");
  REQUIRE(value.has_value());
  CHECK(value->operator[]("text").asInteger(9) == 9);
  CHECK(value->operator[]("count").asString().empty());
  CHECK(value->operator[]("count").asBool(true));
  CHECK(value->operator[]("flag").asArray().empty());
}

TEST_CASE("A member set twice keeps one value, in its original place") {
  auto body = Json::object();
  body.set("first", static_cast<int64_t>(1));
  body.set("second", static_cast<int64_t>(2));
  body.set("first", static_cast<int64_t>(3));
  CHECK(body.text() == R"({"first":3,"second":2})");
}

}  // namespace caldril::host
