#pragma once

#include <dirent.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <sys/wait.h>
#endif
#include <unistd.h>

#include <array>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#ifdef _WIN32
#include <vector>

#include "SimWin32.h"
#endif

#include "SimHttpRoutes.h"

#include "SimHttpLog.h"

namespace sim_http_fetch {

// Firmware HTTP timeouts. On the device each one limits a single wait (to
// connect, or for the next data), not the whole transfer. 5 s is the
// Arduino HTTPClient and ESP-IDF default.
struct Timeouts {
  unsigned long connectMs = 5000;
  unsigned long readMs = 5000;
};

struct Response {
  int statusCode = 0;
  int curlExitCode = 0;
  std::string body;
  std::map<std::string, std::string> headers;
  std::map<std::string, std::string> combinedHeaders;
};

inline bool startsWith(const std::string& value, const char* prefix) { return value.rfind(prefix, 0) == 0; }

inline std::string shellQuote(const std::string& value) {
  std::string out = "'";
  for (char c : value) {
    if (c == '\'')
      out += "'\\''";
    else
      out += c;
  }
  out += "'";
  return out;
}

inline int hexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

inline std::string urlDecode(std::string value) {
  std::string out;
  out.reserve(value.size());
  for (size_t i = 0; i < value.size(); ++i) {
    if (value[i] == '%' && i + 2 < value.size()) {
      int hi = hexValue(value[i + 1]);
      int lo = hexValue(value[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back(value[i]);
  }
  return out;
}

inline std::string basenameFromUrl(const std::string& url) {
  size_t end = url.find_first_of("?#");
  std::string path = url.substr(0, end == std::string::npos ? url.size() : end);
  size_t slash = path.find_last_of('/');
  return urlDecode(slash == std::string::npos ? path : path.substr(slash + 1));
}

inline bool readFile(const std::string& path, std::string& out) {
  FILE* file = std::fopen(path.c_str(), "rb");
  if (!file) return false;

  out.clear();
  std::array<char, 8192> buffer{};
  while (true) {
    size_t n = std::fread(buffer.data(), 1, buffer.size(), file);
    if (n > 0) out.append(buffer.data(), n);
    if (n < buffer.size()) {
      if (std::ferror(file)) {
        std::fclose(file);
        return false;
      }
      break;
    }
  }

  std::fclose(file);
  return true;
}

inline bool isDirectory(const std::string& path) {
  struct stat st{};
  return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

inline bool findFileByBasename(const std::string& dir, const std::string& name, std::string& outPath, int depth = 0) {
  if (depth > 5) return false;

  DIR* handle = opendir(dir.c_str());
  if (!handle) return false;

  while (dirent* entry = readdir(handle)) {
    std::string entryName = entry->d_name;
    if (entryName == "." || entryName == "..") continue;

    std::string path = dir;
    if (!path.empty() && path.back() != '/') path += '/';
    path += entryName;

    if (entryName == name) {
      outPath = path;
      closedir(handle);
      return true;
    }

    if (isDirectory(path) && findFileByBasename(path, name, outPath, depth + 1)) {
      closedir(handle);
      return true;
    }
  }

  closedir(handle);
  return false;
}

inline bool fetchFromFileUrl(const std::string& url, Response& out) {
  if (!startsWith(url, "file://")) return false;

  std::string path = urlDecode(url.substr(strlen("file://")));
  if (startsWith(path, "localhost/")) path = path.substr(strlen("localhost"));

  if (readFile(path, out.body)) {
    out.statusCode = 200;
  } else {
    out.body.clear();
    out.statusCode = 404;
  }
  return true;
}

inline bool fetchFromMockRoot(const std::string& url, Response& out) {
  const char* root = std::getenv("CROSSPOINT_SIM_HTTP_MOCK_ROOT");
  if (!root || root[0] == '\0') return false;

  std::string name = basenameFromUrl(url);
  if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos ||
      name.find('\\') != std::string::npos) {
    return false;
  }

  std::string path = root;
  if (!path.empty() && path.back() != '/') path += '/';
  path += name;

  if (!readFile(path, out.body)) {
    std::string nestedPath;
    if (!findFileByBasename(root, name, nestedPath) || !readFile(nestedPath, out.body)) return false;
  }

  if (!out.body.empty()) {
    out.statusCode = 200;
    return true;
  }
  return false;
}

inline bool fetchWithCurl(const std::string& url, const char* method, const std::map<std::string, std::string>& headers,
                          const std::string& basicAuth, const char* body, Response& out, bool followRedirects = true,
                          const Timeouts& timeouts = {}) {
#ifdef _WIN32
  // No /tmp on Windows: the template lives in %TEMP%.
  const char* tempDir = std::getenv("TEMP");
  const std::string tmpPattern = std::string(tempDir && tempDir[0] ? tempDir : ".") + "\\crosspoint-sim-http-XXXXXX";
  std::vector<char> tmpBuffer(tmpPattern.begin(), tmpPattern.end());
  tmpBuffer.push_back('\0');
  char* tmpTemplate = tmpBuffer.data();
#else
  char tmpTemplate[] = "/tmp/crosspoint-sim-http-XXXXXX";
#endif
  int fd = mkstemp(tmpTemplate);
  if (fd < 0) return false;
  close(fd);

  // curl has no read timeout; "under 1 byte/s for N seconds" is the closest.
  const unsigned long readSeconds = timeouts.readMs < 1000 ? 1 : (timeouts.readMs + 999) / 1000;
  const std::string verb = method ? method : "GET";
  std::string statusText;
#ifdef _WIN32
  // No shell: cmd.exe would expand %NAME% and end the quoting at any '"' in a
  // URL, header or body. curl gets each argument as it is, and the body from a
  // file, which also keeps large bodies off the 32 KiB command line.
  char connectSeconds[32];
  snprintf(connectSeconds, sizeof(connectSeconds), "%.3f", timeouts.connectMs / 1000.0);
  std::vector<std::string> args = {"-sS", "-D", "-", "--connect-timeout", connectSeconds, "--speed-limit", "1",
                                   "--speed-time", std::to_string(readSeconds)};
  if (followRedirects) args.push_back("-L");
  // The temp paths come from getenv("TEMP") in the narrow code page; curl gets UTF-8.
  args.insert(args.end(), {"-o", sim_win32::narrowToUtf8(tmpTemplate), "-w", "%{http_code}"});
  // -X HEAD would make curl wait for the body the headers announce.
  if (verb == "HEAD") {
    args.push_back("--head");
  } else if (verb != "GET") {
    args.insert(args.end(), {"-X", verb});
  }
  for (const auto& header : headers) {
    args.insert(args.end(), {"-H", header.first + ": " + header.second});
  }
  if (!basicAuth.empty()) args.insert(args.end(), {"-u", basicAuth});
  std::string bodyPath;
  if (body) {
    std::vector<char> bodyTemplate(tmpPattern.begin(), tmpPattern.end());
    bodyTemplate.push_back('\0');
    const int bodyFd = mkstemp(bodyTemplate.data());
    if (bodyFd < 0) {
      unlink(tmpTemplate);
      return false;
    }
    const size_t bodyLength = strlen(body);
    const bool written = write(bodyFd, body, static_cast<unsigned>(bodyLength)) == static_cast<int>(bodyLength);
    close(bodyFd);
    bodyPath = bodyTemplate.data();
    if (!written) {
      unlink(bodyPath.c_str());
      unlink(tmpTemplate);
      return false;
    }
    args.insert(args.end(), {"--data-binary", "@" + sim_win32::narrowToUtf8(bodyPath)});
  }
  args.insert(args.end(), {"--url", url});

  const int rc = sim_win32::runCapture("curl", args, statusText);
  if (!bodyPath.empty()) unlink(bodyPath.c_str());
  if (rc < 0) {
    unlink(tmpTemplate);
    return false;
  }
  out.curlExitCode = rc;
#else
  char limits[96];
  snprintf(limits, sizeof(limits), "--connect-timeout %.3f --speed-limit 1 --speed-time %lu ",
           timeouts.connectMs / 1000.0, readSeconds);
  std::string cmd = "curl -sS -D - ";
  cmd += limits;
  if (followRedirects) cmd += "-L ";
  cmd += "-o " + shellQuote(tmpTemplate);
  cmd += " -w '%{http_code}'";
  // -X HEAD would make curl wait for the body the headers announce.
  if (verb == "HEAD") {
    cmd += " --head";
  } else if (verb != "GET") {
    cmd += " -X " + shellQuote(verb);
  }
  for (const auto& header : headers) {
    cmd += " -H " + shellQuote(header.first + ": " + header.second);
  }
  if (!basicAuth.empty()) cmd += " -u " + shellQuote(basicAuth);
  if (body) cmd += " --data-binary " + shellQuote(body);
  cmd += " " + shellQuote(url);

  FILE* pipe = popen(cmd.c_str(), "r");
  if (!pipe) {
    unlink(tmpTemplate);
    return false;
  }

  std::array<char, 64> statusBuffer{};
  while (fgets(statusBuffer.data(), static_cast<int>(statusBuffer.size()), pipe)) {
    statusText += statusBuffer.data();
  }
  const int rc = pclose(pipe);
  if (rc >= 0 && WIFEXITED(rc)) out.curlExitCode = WEXITSTATUS(rc);
#endif

  bool readOk = readFile(tmpTemplate, out.body);
  unlink(tmpTemplate);
  // --head writes the headers to the output file too; a HEAD response has no body.
  if (!readOk || verb == "HEAD") out.body.clear();

  size_t start = 0;
  while (start < statusText.size()) {
    const size_t end = statusText.find('\n', start);
    std::string line = statusText.substr(start, end == std::string::npos ? end : end - start);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (startsWith(line, "HTTP/")) {
      out.headers.clear();
      out.combinedHeaders.clear();
    } else if (const size_t colon = line.find(':'); colon != std::string::npos) {
      std::string name = line.substr(0, colon);
      for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      const size_t value = line.find_first_not_of(" \t", colon + 1);
      std::string field = value == std::string::npos ? "" : line.substr(value);
      auto [it, inserted] = out.headers.try_emplace(name, field);
      if (!inserted) {
        auto& combined = out.combinedHeaders.try_emplace(name, it->second).first->second;
        combined += ", ";
        combined += field;
        it->second = std::move(field);
      }
    } else if (!line.empty()) {
      out.statusCode = std::atoi(line.c_str());
    }
    if (end == std::string::npos) break;
    start = end + 1;
  }
  return rc == 0 || out.statusCode > 0 || !out.body.empty();
}

inline bool fetch(const std::string& url, const char* method, const std::map<std::string, std::string>& headers,
                  const std::string& basicAuth, const char* body, Response& out, bool followRedirects = true,
                  const Timeouts& timeouts = {}) {
  out = Response{};
  const auto started = std::chrono::steady_clock::now();
  const char* source = "network";
  bool ok = true;
  const sim_http_routes::Result route =
      sim_http_routes::respond(url, method, headers, out.statusCode, out.headers, out.body);
  if (route == sim_http_routes::Result::Answered) {
    source = "route";
  } else if (route == sim_http_routes::Result::Refused) {
    source = "route";
    out.curlExitCode = 7;  // what curl reports when it cannot connect
    ok = false;
  } else if (fetchFromMockRoot(url, out)) {
    source = "mock";
  } else if (fetchFromFileUrl(url, out)) {
    source = "file";
  } else {
    ok = fetchWithCurl(url, method, headers, basicAuth, body, out, followRedirects, timeouts);
  }
  const auto elapsed = std::chrono::steady_clock::now() - started;
  sim_http_log::record({method, url, headers, basicAuth, body, out.statusCode, out.body.size(), out.curlExitCode,
                        source,
                        static_cast<unsigned long>(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count())});
  return ok;
}

}  // namespace sim_http_fetch
