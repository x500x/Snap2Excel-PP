#pragma once
// Minimal subset of the YAML dialect used by PaddleX `inference.yml` files:
//   nested block mappings, block sequences, plain / single-quoted / double-quoted scalars.
// Only what the model configs actually contain is supported; anything else throws.
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace tr {

struct YamlNode;
using YamlPtr = std::shared_ptr<YamlNode>;

struct YamlNode {
  enum Kind { kScalar, kMap, kSeq } kind = kScalar;
  std::string scalar;
  std::map<std::string, YamlPtr> map;
  std::vector<YamlPtr> seq;
  bool quoted = false;  // scalar came from a quoted form (so "" is the empty string)

  bool has(const std::string& k) const { return kind == kMap && map.count(k); }
  const YamlNode& at(const std::string& k) const {
    auto it = map.find(k);
    if (kind != kMap || it == map.end()) throw std::runtime_error("yaml: missing key " + k);
    return *it->second;
  }
  std::string str() const {
    if (kind != kScalar) throw std::runtime_error("yaml: not a scalar");
    return scalar;
  }
  double num() const { return std::stod(scalar); }
  long long integer() const { return std::stoll(scalar); }
};

namespace yaml_detail {

inline std::string rtrim(std::string s) {
  while (!s.empty() && (s.back() == ' ' || s.back() == '\r' || s.back() == '\t')) s.pop_back();
  return s;
}
inline int indentOf(const std::string& line) {
  int i = 0;
  while (i < (int)line.size() && line[i] == ' ') ++i;
  return i;
}
inline bool isBlank(const std::string& line) {
  for (char c : line)
    if (c != ' ' && c != '\t' && c != '\r') return false;
  return true;
}

// Strips a trailing `# comment` that is outside quotes.
inline std::string stripComment(const std::string& s) {
  bool sq = false, dq = false;
  for (size_t i = 0; i < s.size(); ++i) {
    char c = s[i];
    if (c == '\'' && !dq) sq = !sq;
    else if (c == '"' && !sq) dq = !dq;
    else if (c == '#' && !sq && !dq && (i == 0 || s[i - 1] == ' ')) return rtrim(s.substr(0, i));
  }
  return rtrim(s);
}

inline std::string ltrim(std::string s) {
  size_t i = 0;
  while (i < s.size() && (s[i] == ' ' || s[i] == '	')) ++i;
  return s.substr(i);
}

inline std::string parseScalar(const std::string& raw, bool* quoted) {
  std::string s = ltrim(stripComment(raw));
  *quoted = false;
  if (s.empty()) return s;
  if (s.size() >= 2 && s.front() == '\'' && s.back() == '\'') {
    *quoted = true;
    std::string out;
    for (size_t i = 1; i + 1 < s.size(); ++i) {
      if (s[i] == '\'' && i + 2 < s.size() && s[i + 1] == '\'') {
        out += '\'';
        ++i;
      } else {
        out += s[i];
      }
    }
    return out;
  }
  if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
    *quoted = true;
    return s.substr(1, s.size() - 2);
  }
  return s;
}

// Parse a `- ` item tail; may itself start a nested map (`- key: value`).
inline YamlPtr parseBlock(const std::vector<std::string>& lines, size_t& i, int indent);

inline YamlPtr parseSeqItem(const std::string& rest, const std::vector<std::string>& lines,
                            size_t& i, int itemIndent) {
  auto node = std::make_shared<YamlNode>();
  std::string r = stripComment(rest);
  if (r.empty()) {
    // Nested block follows on deeper-indented lines.
    if (i < lines.size() && !isBlank(lines[i]) && indentOf(lines[i]) > itemIndent) {
      return parseBlock(lines, i, indentOf(lines[i]));
    }
    node->kind = YamlNode::kScalar;
    return node;
  }
  // Inline nested sequence: `- - 1` (a sequence whose first item is itself a sequence).
  if (r.rfind("- ", 0) == 0) {
    node->kind = YamlNode::kSeq;
    int innerIndent = itemIndent + 2;
    node->seq.push_back(parseSeqItem(r.substr(2), lines, i, innerIndent));
    while (i < lines.size()) {
      if (isBlank(lines[i])) { ++i; continue; }
      if (indentOf(lines[i]) != innerIndent) break;
      const std::string& line = lines[i];
      if (line[innerIndent] != '-') break;
      std::string rest2 = (innerIndent + 1 < (int)line.size()) ? line.substr(innerIndent + 1) : "";
      if (!rest2.empty() && rest2[0] == ' ') rest2 = rest2.substr(1);
      ++i;
      node->seq.push_back(parseSeqItem(rest2, lines, i, innerIndent));
    }
    return node;
  }

  // Inline `key: value` inside a sequence item -> nested map.
  size_t colon = std::string::npos;
  bool sq = false, dq = false;
  for (size_t k = 0; k < r.size(); ++k) {
    char c = r[k];
    if (c == '\'' && !dq) sq = !sq;
    else if (c == '"' && !sq) dq = !dq;
    else if (c == ':' && !sq && !dq && (k + 1 == r.size() || r[k + 1] == ' ')) {
      colon = k;
      break;
    }
  }
  if (colon != std::string::npos) {
    node->kind = YamlNode::kMap;
    std::string key = parseScalar(r.substr(0, colon), &sq);
    std::string val = r.substr(colon + 1);
    auto child = std::make_shared<YamlNode>();
    std::string v = stripComment(val);
    if (v.empty()) {
      if (i < lines.size() && !isBlank(lines[i]) && indentOf(lines[i]) > itemIndent) {
        child = parseBlock(lines, i, indentOf(lines[i]));
      }
    } else {
      bool q = false;
      child->scalar = parseScalar(val, &q);
      child->quoted = q;
    }
    node->map[key] = child;
    // Continue the same mapping with following lines at itemIndent+2.
    while (i < lines.size()) {
      if (isBlank(lines[i])) { ++i; continue; }
      int ind = indentOf(lines[i]);
      if (ind <= itemIndent) break;
      if (ind < itemIndent + 2) break;
      std::string line = stripComment(lines[i]);
      size_t c2 = line.find(':');
      if (c2 == std::string::npos) break;
      bool q2 = false;
      std::string k2 = parseScalar(line.substr(0, c2), &q2);
      std::string v2 = line.substr(c2 + 1);
      ++i;
      auto ch = std::make_shared<YamlNode>();
      if (stripComment(v2).empty()) {
        if (i < lines.size() && !isBlank(lines[i]) && indentOf(lines[i]) > ind)
          ch = parseBlock(lines, i, indentOf(lines[i]));
      } else {
        bool qq = false;
        ch->scalar = parseScalar(v2, &qq);
        ch->quoted = qq;
      }
      node->map[k2] = ch;
    }
    return node;
  }
  bool q = false;
  node->scalar = parseScalar(rest, &q);
  node->quoted = q;
  return node;
}

inline YamlPtr parseBlock(const std::vector<std::string>& lines, size_t& i, int indent) {
  auto node = std::make_shared<YamlNode>();
  // Determine whether this block is a sequence or a mapping by the first real line.
  while (i < lines.size() && isBlank(lines[i])) ++i;
  if (i >= lines.size()) return node;
  bool isSeq = (indentOf(lines[i]) == indent && lines[i][indent] == '-' &&
                (indent + 1 == (int)lines[i].size() || lines[i][indent + 1] == ' '));
  node->kind = isSeq ? YamlNode::kSeq : YamlNode::kMap;

  while (i < lines.size()) {
    if (isBlank(lines[i])) { ++i; continue; }
    int ind = indentOf(lines[i]);
    if (ind != indent) break;
    const std::string& line = lines[i];
    if (isSeq) {
      if (line[indent] != '-' || (indent + 1 < (int)line.size() && line[indent + 1] != ' ')) break;
      std::string rest = (indent + 2 <= (int)line.size()) ? line.substr(indent + 2) : "";
      ++i;
      node->seq.push_back(parseSeqItem(rest, lines, i, indent));
    } else {
      std::string stripped = stripComment(line);
      size_t colon = std::string::npos;
      bool sq = false, dq = false;
      for (size_t k = 0; k < stripped.size(); ++k) {
        char c = stripped[k];
        if (c == '\'' && !dq) sq = !sq;
        else if (c == '"' && !sq) dq = !dq;
        else if (c == ':' && !sq && !dq && (k + 1 == stripped.size() || stripped[k + 1] == ' ')) {
          colon = k;
          break;
        }
      }
      if (colon == std::string::npos) break;
      std::string key = parseScalar(stripped.substr(0, colon), &sq);
      std::string val = stripped.substr(colon + 1);
      ++i;
      auto child = std::make_shared<YamlNode>();
      std::string valTrim = ltrim(stripComment(val));
      bool blockFollows = valTrim.empty() || valTrim[0] == '&';
      if (blockFollows) {
        if (i < lines.size() && !isBlank(lines[i])) {
          int nind = indentOf(lines[i]);
          // Nested block (deeper indent), or an "indentless" sequence at the same indent
          // (`key:\n- item`), which is the style PaddleX configs use.
          if (nind > indent) {
            child = parseBlock(lines, i, nind);
          } else if (nind == indent && nind + 1 < (int)lines[i].size() &&
                     lines[i][nind] == '-' && lines[i][nind + 1] == ' ') {
            child = parseBlock(lines, i, nind);
          }
        }
      } else {
        bool q = false;
        child->scalar = parseScalar(val, &q);
        child->quoted = q;
      }
      node->map[key] = child;
    }
  }
  return node;
}

}  // namespace yaml_detail

inline YamlPtr loadYaml(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot open yaml: " + path);
  std::stringstream ss;
  ss << f.rdbuf();
  std::string content = ss.str();
  if (content.size() >= 3 && (unsigned char)content[0] == 0xEF &&
      (unsigned char)content[1] == 0xBB && (unsigned char)content[2] == 0xBF)
    content = content.substr(3);

  std::vector<std::string> lines;
  std::string cur;
  for (char c : content) {
    if (c == '\n') {
      lines.push_back(cur);
      cur.clear();
    } else {
      cur += c;
    }
  }
  if (!cur.empty()) lines.push_back(cur);

  size_t i = 0;
  // Skip leading document marker lines.
  while (i < lines.size() && (yaml_detail::isBlank(lines[i]) || lines[i].rfind("---", 0) == 0)) ++i;
  if (i >= lines.size()) return std::make_shared<YamlNode>();
  return yaml_detail::parseBlock(lines, i, yaml_detail::indentOf(lines[i]));
}

}  // namespace tr
