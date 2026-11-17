// Minimal JSON parser/writer used by the lanhub pool client.
//
// The old btcpuzzle.info client only needed to pick a few flat strings out of
// the response with hand written substring searches.  lanhub responses are
// structured (chunks[] -> task -> proof_hash160s[]) and error bodies are nested
// as well, so a real (small) parser is worth the few hundred lines.  No third
// party dependency is pulled in on purpose: the client must build with nothing
// but the MSVC / CUDA toolchain.

#ifndef LANHUB_JSON_H
#define LANHUB_JSON_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include <map>

class JsonValue {
public:
	enum Type { NUL, BOOL, NUMBER, STRING, ARRAY, OBJECT };

	JsonValue();

	Type type() const { return t_; }
	bool isNull() const { return t_ == NUL; }
	bool isBool() const { return t_ == BOOL; }
	bool isNumber() const { return t_ == NUMBER; }
	bool isString() const { return t_ == STRING; }
	bool isArray() const { return t_ == ARRAY; }
	bool isObject() const { return t_ == OBJECT; }

	bool asBool(bool def = false) const;
	long long asInt64(long long def = 0) const;
	double asDouble(double def = 0.0) const;
	const std::string& asString() const;

	// Array access.  Out of range returns a shared null value.
	std::size_t size() const;
	const JsonValue& at(std::size_t i) const;
	const JsonValue& operator[](std::size_t i) const { return at(i); }

	// Object access.
	bool has(const std::string& key) const;
	const JsonValue& operator[](const std::string& key) const;
	const JsonValue& get(const std::string& key) const { return (*this)[key]; }

	// Convenience getters with defaults (never throw).
	std::string stringOr(const std::string& key, const std::string& def = std::string()) const;
	long long intOr(const std::string& key, long long def = 0) const;
	bool boolOr(const std::string& key, bool def = false) const;

	static bool parse(const std::string& text, JsonValue& out, std::string& error);

private:
	friend class JsonParser;

	Type t_;
	bool b_;
	std::string num_;
	std::string str_;
	std::vector<JsonValue> arr_;
	std::map<std::string, JsonValue> obj_;
};

// Escape a UTF-8 string for embedding in a JSON string literal (without quotes).
std::string jsonEscape(const std::string& s);
// Quoted JSON string literal.
std::string jsonQuote(const std::string& s);

#endif // LANHUB_JSON_H
