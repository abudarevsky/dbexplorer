#include <sstream>
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"

#include "dbexplorer/services/csv_record.hpp"

namespace {
using dbexplorer::services::CsvError;
using dbexplorer::services::CsvReadOptions;
using dbexplorer::services::CsvRecord;
using dbexplorer::services::CsvRecordReader;

std::vector<std::vector<std::string>> read_all(const std::string& text,
                                               CsvReadOptions options = {}) {
  std::istringstream input(text);
  CsvRecordReader reader{input, options};
  std::vector<std::vector<std::string>> records;
  CsvRecord record;
  while (reader.next(record)) records.push_back(record.fields);
  return records;
}

}  // namespace

TEST_CASE("The reader splits records on CRLF and LF", "[csv]") {
  const auto records = read_all("a,b\r\n1,2\n3,4");
  REQUIRE(records.size() == 3);
  REQUIRE(records[0] == std::vector<std::string>{"a", "b"});
  REQUIRE(records[1] == std::vector<std::string>{"1", "2"});
  // A final record without a newline is still a record.
  REQUIRE(records[2] == std::vector<std::string>{"3", "4"});
}

TEST_CASE("A quoted field may contain a newline", "[csv]") {
  const std::string text = std::string{"name,note\nada,\"line one\nline two\"\n"};
  const auto records = read_all(text);
  REQUIRE(records.size() == 2);
  REQUIRE(records[1].size() == 2);
  REQUIRE(records[1][1] == "line one\nline two");
}

TEST_CASE("Doubled quotes become one quote", "[csv]") {
  const auto records = read_all(R"(a,"say ""hi""",c)");
  REQUIRE(records.size() == 1);
  REQUIRE(records[0] == std::vector<std::string>{"a", "say \"hi\"", "c"});
}

TEST_CASE("Blank lines are skipped", "[csv]") {
  const auto records = read_all("a,b\n\n\nc,d\n");
  REQUIRE(records.size() == 2);
  REQUIRE(records[1] == std::vector<std::string>{"c", "d"});
}

TEST_CASE("Malformed quoting is rejected with a position", "[csv]") {
  {
    std::istringstream input("a,\"b\"c\n");
    CsvRecordReader reader{input};
    CsvRecord record;
    REQUIRE_THROWS_AS(reader.next(record), CsvError);
  }
  {
    // Text after a closing quote is malformed.
    std::istringstream input(R"(a,"b"x,c)");
    CsvRecordReader reader{input};
    CsvRecord record;
    REQUIRE_THROWS_AS(reader.next(record), CsvError);
  }
  {
    // A quote in the middle of an unquoted field is malformed.
    std::istringstream input("a,b\"c,d\n");
    CsvRecordReader reader{input};
    CsvRecord record;
    REQUIRE_THROWS_AS(reader.next(record), CsvError);
  }
  {
    // An unterminated quoted field runs into the end of the file.
    std::istringstream input("a,\"unterminated\n");
    CsvRecordReader reader{input};
    CsvRecord record;
    REQUIRE_THROWS_AS(reader.next(record), CsvError);
  }
}

TEST_CASE("Oversized records and fields are bounded", "[csv]") {
  CsvReadOptions options;
  options.max_field_bytes = 16;
  REQUIRE_THROWS_AS(read_all("a," + std::string(64, 'x') + "\n", options), CsvError);
  options.max_field_bytes = 1024;
  options.max_record_bytes = 32;
  REQUIRE_THROWS_AS(read_all(std::string(64, 'x') + ",b\n", options), CsvError);
}

TEST_CASE("Delimiters and quotes count toward the record limit", "[csv]") {
  // A line of nothing but commas has a one byte payload but 4096 syntax bytes.
  CsvReadOptions options;
  options.max_record_bytes = 16;
  options.max_field_bytes = 4096;
  REQUIRE_THROWS_AS(read_all(std::string(4096, ',') + "\n", options), CsvError);
  // Quote syntax counts too: an all-quotes line is not small because its
  // payload is empty.
  REQUIRE_THROWS_AS(read_all(std::string(64, '"') + std::string(64, '"') + "\n", options),
                    CsvError);
}

TEST_CASE("A record with too many fields is refused", "[csv]") {
  CsvReadOptions options;
  options.max_fields = 8;
  REQUIRE(read_all("a,b,c\n", options).size() == 1);  // under the limit
  REQUIRE_THROWS_AS(read_all("a" + std::string(200, ',') + "a\n", options), CsvError);
}

TEST_CASE("Empty fields stay distinct from missing fields", "[csv]") {
  const auto records = read_all("a,,b\n,\n");
  REQUIRE(records.size() == 2);
  REQUIRE(records[0] == std::vector<std::string>{"a", "", "b"});
  REQUIRE(records[1] == std::vector<std::string>{"", ""});
}

TEST_CASE("A read failure is not reported as end of file", "[csv]") {
  std::istringstream input("a,b\nc,d\n");
  CsvRecordReader reader{input};
  CsvRecord record;
  REQUIRE(reader.next(record));

  // A stream in a failed state means "the read broke", never "the file ended".
  input.setstate(std::ios_base::badbit);
  bool threw = false;
  try {
    reader.next(record);
  } catch (const CsvError& error) {
    threw = true;
    REQUIRE(error.kind() == CsvError::Kind::ReadFailure);
  }
  REQUIRE(threw);
}

namespace {
// Runs the whole input under one record cap and reports the outcome, so a
// boundary case can assert the exact failure kind and position.
struct ProbeOutcome {
  bool threw = false;
  CsvError::Kind kind{};
  std::size_t record = 0;
  std::size_t column = 0;
  std::vector<std::vector<std::string>> records;
};

ProbeOutcome probe(const std::string& text, std::size_t max_record_bytes,
                   std::size_t max_field_bytes = 1024) {
  CsvReadOptions options;
  options.max_record_bytes = max_record_bytes;
  options.max_field_bytes = max_field_bytes;
  ProbeOutcome outcome;
  try {
    outcome.records = read_all(text, options);
  } catch (const CsvError& error) {
    outcome.threw = true;
    outcome.kind = error.kind();
    outcome.record = error.record();
    outcome.column = error.column();
  }
  return outcome;
}
}  // namespace

TEST_CASE("Payload bytes are charged exactly once at the record limit", "[csv]") {
  // `abc\n` is four input bytes. The old accounting charged the payload once
  // when it was consumed and again when it was appended, so it rejected this
  // record against a four byte cap; every byte must be charged once.
  REQUIRE_FALSE(probe("abc\n", 4).threw);
  // One byte more is room to spare, one byte less is over the limit: the
  // bound is checked at exactly the consumed byte count.
  REQUIRE_FALSE(probe("abc\n", 5).threw);
  const auto tight = probe("abc\n", 3);
  REQUIRE(tight.threw);
  REQUIRE(tight.kind == CsvError::Kind::TooLarge);
  REQUIRE(tight.record == 1);  // the error position is intact
}

TEST_CASE("A quoted field with doubled quotes is charged once per byte", "[csv]") {
  // `"a""b"\n` is seven input bytes: opening quote, payload a, the doubled
  // quote, payload b, closing quote and the line end. The old code charged
  // each doubled quote one byte too often.
  const auto at_cap = probe("\"a\"\"b\"\n", 7);
  REQUIRE_FALSE(at_cap.threw);
  REQUIRE(at_cap.records.size() == 1);
  REQUIRE(at_cap.records[0] == std::vector<std::string>{"a\"b"});
  const auto under = probe("\"a\"\"b\"\n", 6);
  REQUIRE(under.threw);
  REQUIRE(under.kind == CsvError::Kind::TooLarge);
}

TEST_CASE("A delimiter-only record is charged once per byte", "[csv]") {
  // `,,,\n` is four input bytes. The old code charged every delimiter twice.
  const auto at_cap = probe(",,,\n", 4);
  REQUIRE_FALSE(at_cap.threw);
  REQUIRE(at_cap.records.size() == 1);
  REQUIRE(at_cap.records[0] == std::vector<std::string>{"", "", "", ""});
  const auto under = probe(",,,\n", 3);
  REQUIRE(under.threw);
  REQUIRE(under.kind == CsvError::Kind::TooLarge);
}

TEST_CASE("CRLF counts as two checked bytes", "[csv]") {
  // `a\r\n` is three input bytes. The old code charged the CR but returned
  // from the line-end path without a check, so it accepted a two byte cap.
  REQUIRE_FALSE(probe("a\r\n", 3).threw);
  const auto tight = probe("a\r\n", 2);
  REQUIRE(tight.threw);
  REQUIRE(tight.kind == CsvError::Kind::TooLarge);
  REQUIRE(tight.record == 1);
}

TEST_CASE("A skipped blank line does not inherit a record's byte count", "[csv]") {
  // `abc\r\n` fills the cap exactly. The blank CRLF line that follows is not
  // a record, and its bytes must not be charged against — or refused by —
  // the previous record's counters.
  const auto records = probe("abc\r\n\r\nd\r\n", 5);
  REQUIRE_FALSE(records.threw);
  REQUIRE(records.records.size() == 2);
  REQUIRE(records.records[0] == std::vector<std::string>{"abc"});
  REQUIRE(records.records[1] == std::vector<std::string>{"d"});
}

TEST_CASE("An unterminated final record is checked at end of input", "[csv]") {
  // `abc` with no line end still consumes three bytes, and the old reader
  // returned it without a final check.
  const auto at_cap = probe("abc", 3);
  REQUIRE_FALSE(at_cap.threw);
  REQUIRE(at_cap.records.size() == 1);
  REQUIRE(at_cap.records[0] == std::vector<std::string>{"abc"});
  const auto tight = probe("abc", 2);
  REQUIRE(tight.threw);
  REQUIRE(tight.kind == CsvError::Kind::TooLarge);

  // The final field of an unterminated record is field-size checked too:
  // four payload bytes against a three byte field cap must fail.
  const auto field_overflow = probe("abcd", 1024, 3);
  REQUIRE(field_overflow.threw);
  REQUIRE(field_overflow.kind == CsvError::Kind::TooLarge);
}

TEST_CASE("Quote syntax is charged even when the payload is empty", "[csv]") {
  // `""\n` is three input bytes. The old code never checked this path at
  // all, so it passed a one byte cap; quote characters are input bytes too.
  const auto one_byte = probe("\"\"\n", 1);
  REQUIRE(one_byte.threw);
  REQUIRE(one_byte.kind == CsvError::Kind::TooLarge);
  REQUIRE(one_byte.record == 1);  // the error position is intact
  const auto at_cap = probe("\"\"\n", 3);
  REQUIRE_FALSE(at_cap.threw);
  REQUIRE(at_cap.records.size() == 1);
  REQUIRE(at_cap.records[0] == std::vector<std::string>{""});
}
