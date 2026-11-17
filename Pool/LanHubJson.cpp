#include "LanHubJson.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

const JsonValue& NullValue() {
	static const JsonValue v;
	return v;
}

void appendUtf8(std::string& out, unsigned int cp) {
	if (cp <= 0x7F) {
		out.push_back((char)cp);
	} else if (cp <= 0x7FF) {
		out.push_back((char)(0xC0 | (cp >> 6)));
		out.push_back((char)(0x80 | (cp & 0x3F)));
	} else if (cp <= 0xFFFF) {
		out.push_back((char)(0xE0 | (cp >> 12)));
		out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
		out.push_back((char)(0x80 | (cp & 0x3F)));
	} else {
		out.push_back((char)(0xF0 | (cp >> 18)));
		out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
		out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
		out.push_back((char)(0x80 | (cp & 0x3F)));
	}
}

bool hex4(const std::string& s, std::size_t pos, unsigned int& out) {
	if (pos + 4 > s.size()) return false;
	unsigned int v = 0;
	for (int i = 0; i < 4; ++i) {
		char c = s[pos + i];
		v <<= 4;
		if (c >= '0' && c <= '9') v |= (unsigned int)(c - '0');
		else if (c >= 'a' && c <= 'f') v |= (unsigned int)(c - 'a' + 10);
		else if (c >= 'A' && c <= 'F') v |= (unsigned int)(c - 'A' + 10);
		else return false;
	}
	out = v;
	return true;
}

} // namespace

class JsonParser {
public:
	explicit JsonParser(const std::string& text) : s_(text), i_(0), depth_(0) {}

	bool parse(JsonValue& out, std::string& error) {
		skipWs();
		if (!parseValue(out, error)) return false;
		skipWs();
		if (i_ != s_.size()) {
			error = "trailing characters at offset " + std::to_string((long long)i_);
			return false;
		}
		return true;
	}

private:
	const std::string& s_;
	std::size_t i_;
	int depth_;

	bool fail(const std::string& msg, std::string& error) {
		error = msg + " at offset " + std::to_string((long long)i_);
		return false;
	}

	void skipWs() {
		while (i_ < s_.size()) {
			char c = s_[i_];
			if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++i_;
			else break;
		}
	}

	bool parseValue(JsonValue& out, std::string& error) {
		skipWs();
		if (i_ >= s_.size()) return fail("unexpected end of input", error);
		char c = s_[i_];
		switch (c) {
		case '{': return parseObject(out, error);
		case '[': return parseArray(out, error);
		case '"': {
			out.t_ = JsonValue::STRING;
			return parseString(out.str_, error);
		}
		case 't':
			if (s_.compare(i_, 4, "true") == 0) {
				i_ += 4;
				out.t_ = JsonValue::BOOL;
				out.b_ = true;
				return true;
			}
			return fail("invalid literal", error);
		case 'f':
			if (s_.compare(i_, 5, "false") == 0) {
				i_ += 5;
				out.t_ = JsonValue::BOOL;
				out.b_ = false;
				return true;
			}
			return fail("invalid literal", error);
		case 'n':
			if (s_.compare(i_, 4, "null") == 0) {
				i_ += 4;
				out.t_ = JsonValue::NUL;
				return true;
			}
			return fail("invalid literal", error);
		default:
			if (c == '-' || (c >= '0' && c <= '9')) return parseNumber(out, error);
			return fail("unexpected character", error);
		}
	}

	bool parseNumber(JsonValue& out, std::string& error) {
		std::size_t start = i_;
		if (i_ < s_.size() && s_[i_] == '-') ++i_;
		if (i_ >= s_.size() || !(s_[i_] >= '0' && s_[i_] <= '9')) return fail("invalid number", error);
		if (s_[i_] == '0') {
			++i_;
		} else {
			while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') ++i_;
		}
		if (i_ < s_.size() && s_[i_] == '.') {
			++i_;
			if (i_ >= s_.size() || !(s_[i_] >= '0' && s_[i_] <= '9')) return fail("invalid number fraction", error);
			while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') ++i_;
		}
		if (i_ < s_.size() && (s_[i_] == 'e' || s_[i_] == 'E')) {
			++i_;
			if (i_ < s_.size() && (s_[i_] == '+' || s_[i_] == '-')) ++i_;
			if (i_ >= s_.size() || !(s_[i_] >= '0' && s_[i_] <= '9')) return fail("invalid number exponent", error);
			while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') ++i_;
		}
		out.t_ = JsonValue::NUMBER;
		out.num_ = s_.substr(start, i_ - start);
		return true;
	}

	bool parseString(std::string& out, std::string& error) {
		// Caller consumed the opening quote check; consume it here.
		if (i_ >= s_.size() || s_[i_] != '"') return fail("expected string", error);
		++i_;
		out.clear();
		while (i_ < s_.size()) {
			unsigned char c = (unsigned char)s_[i_++];
			if (c == '"') return true;
			if (c == '\\') {
				if (i_ >= s_.size()) return fail("unterminated escape", error);
				char e = s_[i_++];
				switch (e) {
				case '"': out.push_back('"'); break;
				case '\\': out.push_back('\\'); break;
				case '/': out.push_back('/'); break;
				case 'b': out.push_back('\b'); break;
				case 'f': out.push_back('\f'); break;
				case 'n': out.push_back('\n'); break;
				case 'r': out.push_back('\r'); break;
				case 't': out.push_back('\t'); break;
				case 'u': {
					unsigned int cp = 0;
					if (!hex4(s_, i_, cp)) return fail("invalid \\u escape", error);
					i_ += 4;
					if (cp >= 0xD800 && cp <= 0xDBFF) {
						unsigned int lo = 0;
						if (i_ + 6 <= s_.size() && s_[i_] == '\\' && s_[i_ + 1] == 'u' && hex4(s_, i_ + 2, lo) &&
							lo >= 0xDC00 && lo <= 0xDFFF) {
							i_ += 6;
							cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
						} else {
							return fail("unpaired surrogate", error);
						}
					} else if (cp >= 0xDC00 && cp <= 0xDFFF) {
						return fail("unpaired surrogate", error);
					}
					appendUtf8(out, cp);
					break;
				}
				default:
					return fail("invalid escape", error);
				}
			} else if (c < 0x20) {
				return fail("control character in string", error);
			} else {
				out.push_back((char)c);
			}
		}
		return fail("unterminated string", error);
	}

	bool parseArray(JsonValue& out, std::string& error) {
		if (++depth_ > 64) return fail("nesting too deep", error);
		++i_; // '['
		out.t_ = JsonValue::ARRAY;
		out.arr_.clear();
		skipWs();
		if (i_ < s_.size() && s_[i_] == ']') {
			++i_;
			--depth_;
			return true;
		}
		while (true) {
			JsonValue item;
			if (!parseValue(item, error)) return false;
			out.arr_.push_back(item);
			skipWs();
			if (i_ >= s_.size()) return fail("unterminated array", error);
			char c = s_[i_++];
			if (c == ']') break;
			if (c != ',') return fail("expected ',' or ']'", error);
			skipWs();
		}
		--depth_;
		return true;
	}

	bool parseObject(JsonValue& out, std::string& error) {
		if (++depth_ > 64) return fail("nesting too deep", error);
		++i_; // '{'
		out.t_ = JsonValue::OBJECT;
		out.obj_.clear();
		skipWs();
		if (i_ < s_.size() && s_[i_] == '}') {
			++i_;
			--depth_;
			return true;
		}
		while (true) {
			skipWs();
			std::string key;
			if (i_ >= s_.size() || s_[i_] != '"') return fail("expected object key", error);
			if (!parseString(key, error)) return false;
			skipWs();
			if (i_ >= s_.size() || s_[i_] != ':') return fail("expected ':'", error);
			++i_;
			JsonValue val;
			if (!parseValue(val, error)) return false;
			out.obj_[key] = val;
			skipWs();
			if (i_ >= s_.size()) return fail("unterminated object", error);
			char c = s_[i_++];
			if (c == '}') break;
			if (c != ',') return fail("expected ',' or '}'", error);
			skipWs();
		}
		--depth_;
		return true;
	}
};

JsonValue::JsonValue() : t_(NUL), b_(false) {}

bool JsonValue::asBool(bool def) const {
	if (t_ == BOOL) return b_;
	if (t_ == NUMBER) return asInt64(0) != 0;
	return def;
}

long long JsonValue::asInt64(long long def) const {
	if (t_ != NUMBER) return def;
	errno = 0;
	char* end = NULL;
	long long v = std::strtoll(num_.c_str(), &end, 10);
	if (end != NULL && *end == '\0' && errno == 0) return v;
	// Fraction / exponent form: fall back to double.
	double d = std::strtod(num_.c_str(), NULL);
	return (long long)d;
}

double JsonValue::asDouble(double def) const {
	if (t_ != NUMBER) return def;
	char* end = NULL;
	double d = std::strtod(num_.c_str(), &end);
	if (end == NULL || *end != '\0') return def;
	return d;
}

const std::string& JsonValue::asString() const {
	static const std::string empty;
	return t_ == STRING ? str_ : empty;
}

std::size_t JsonValue::size() const {
	if (t_ == ARRAY) return arr_.size();
	if (t_ == OBJECT) return obj_.size();
	return 0;
}

const JsonValue& JsonValue::at(std::size_t i) const {
	if (t_ != ARRAY || i >= arr_.size()) return NullValue();
	return arr_[i];
}

bool JsonValue::has(const std::string& key) const {
	return t_ == OBJECT && obj_.find(key) != obj_.end();
}

const JsonValue& JsonValue::operator[](const std::string& key) const {
	if (t_ != OBJECT) return NullValue();
	std::map<std::string, JsonValue>::const_iterator it = obj_.find(key);
	if (it == obj_.end()) return NullValue();
	return it->second;
}

std::string JsonValue::stringOr(const std::string& key, const std::string& def) const {
	const JsonValue& v = (*this)[key];
	return v.isString() ? v.asString() : def;
}

long long JsonValue::intOr(const std::string& key, long long def) const {
	const JsonValue& v = (*this)[key];
	if (v.isNumber()) return v.asInt64(def);
	if (v.isBool()) return v.asBool() ? 1 : 0;
	return def;
}

bool JsonValue::boolOr(const std::string& key, bool def) const {
	const JsonValue& v = (*this)[key];
	return v.isBool() ? v.asBool() : def;
}

bool JsonValue::parse(const std::string& text, JsonValue& out, std::string& error) {
	JsonParser parser(text);
	out = JsonValue();
	error.clear();
	return parser.parse(out, error);
}

std::string jsonEscape(const std::string& s) {
	std::string out;
	out.reserve(s.size() + 8);
	for (std::size_t i = 0; i < s.size(); ++i) {
		unsigned char c = (unsigned char)s[i];
		switch (c) {
		case '"': out += "\\\""; break;
		case '\\': out += "\\\\"; break;
		case '\b': out += "\\b"; break;
		case '\f': out += "\\f"; break;
		case '\n': out += "\\n"; break;
		case '\r': out += "\\r"; break;
		case '\t': out += "\\t"; break;
		default:
			if (c < 0x20) {
				char buf[8];
				std::snprintf(buf, sizeof(buf), "\\u%04x", (unsigned int)c);
				out += buf;
			} else {
				out.push_back((char)c);
			}
			break;
		}
	}
	return out;
}

std::string jsonQuote(const std::string& s) {
	return "\"" + jsonEscape(s) + "\"";
}
