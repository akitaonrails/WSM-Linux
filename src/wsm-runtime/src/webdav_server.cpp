#include "wsm/webdav_server.hpp"
#include "wsm/paths.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace wsm::runtime {
namespace fs = std::filesystem;

namespace {

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string url_decode(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() &&
            std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            o.push_back(static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16)));
            i += 2;
        } else {
            o.push_back(s[i]);
        }
    }
    return o;
}

std::string url_encode_segment(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string o;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o.push_back(static_cast<char>(c));
        else { o.push_back('%'); o.push_back(hex[c >> 4]); o.push_back(hex[c & 15]); }
    }
    return o;
}

std::string xml_escape(const std::string& s) {
    std::string o;
    for (char c : s) {
        switch (c) {
            case '&': o += "&amp;"; break;
            case '<': o += "&lt;"; break;
            case '>': o += "&gt;"; break;
            case '"': o += "&quot;"; break;
            default: o.push_back(c);
        }
    }
    return o;
}

std::string http_date(std::time_t t) {
    std::tm g{};
    ::gmtime_r(&t, &g);
    char b[64];
    std::strftime(b, sizeof(b), "%a, %d %b %Y %H:%M:%S GMT", &g);
    return b;
}

std::string iso_date(std::time_t t) {
    std::tm g{};
    ::gmtime_r(&t, &g);
    char b[64];
    std::strftime(b, sizeof(b), "%Y-%m-%dT%H:%M:%SZ", &g);
    return b;
}

std::time_t to_time_t(fs::file_time_type ft) {
    using namespace std::chrono;
    auto sys = time_point_cast<system_clock::duration>(ft - fs::file_time_type::clock::now() + system_clock::now());
    return system_clock::to_time_t(sys);
}

bool is_mac_litter(const std::string& name) {
    return name.rfind("._", 0) == 0 || name == ".DS_Store" || name == ".localized" ||
           name == ".metadata_never_index" || name == ".Spotlight-V100" ||
           name == ".Trashes" || name == ".fseventsd" || name == ".hidden";
}

bool is_sensitive_linux_entry(const std::string& name) {
    static const char* skip[] = {
        ".ssh", ".gnupg", ".pki", ".aws", ".kube", ".netrc",
        ".bash_history", ".zsh_history", "keyrings"
    };
    for (const char* s : skip) {
        if (name == s) return true;
    }
    return false;
}

bool send_all(int s, const char* p, size_t n, int flags = 0) {
    while (n) {
        ssize_t k = ::send(s, p, std::min<size_t>(n, 1u << 20), MSG_NOSIGNAL | flags);
        if (k <= 0) return false;
        p += k;
        n -= static_cast<size_t>(k);
    }
    return true;
}
bool send_all(int s, const std::string& d) { return send_all(s, d.data(), d.size()); }

struct Conn {
    int s;
    std::string buf;
    bool fill() {
        char tmp[65536];
        ssize_t k = ::recv(s, tmp, sizeof(tmp), 0);
        if (k <= 0) return false;
        buf.append(tmp, static_cast<size_t>(k));
        return true;
    }
    bool read_line(std::string& line) {
        for (;;) {
            size_t nl = buf.find("\r\n");
            if (nl != std::string::npos) {
                line = buf.substr(0, nl);
                buf.erase(0, nl + 2);
                return true;
            }
            if (buf.size() > 65536 || !fill()) return false;
        }
    }
    template <class F> bool read_body(uint64_t n, F&& sink) {
        while (n) {
            if (buf.empty() && !fill()) return false;
            size_t k = static_cast<size_t>(std::min<uint64_t>(n, buf.size()));
            if (!sink(buf.data(), k)) return false;
            buf.erase(0, k);
            n -= k;
        }
        return true;
    }
    template <class F> bool read_chunked(F&& sink) {
        for (;;) {
            std::string line;
            if (!read_line(line)) return false;
            uint64_t n = std::strtoull(line.c_str(), nullptr, 16);
            if (n == 0) {
                std::string t;
                while (read_line(t) && !t.empty()) {}
                return true;
            }
            if (!read_body(n, sink)) return false;
            std::string crlf;
            if (!read_line(crlf)) return false;
        }
    }
};

struct Request {
    std::string method, path, version;
    std::map<std::string, std::string> h;
    std::string header(const std::string& k) const {
        auto it = h.find(k);
        return it == h.end() ? std::string() : it->second;
    }
};

std::string response(int code, const char* reason, const std::string& body = {},
                     const std::string& type = {}, const std::string& extra = {}) {
    std::ostringstream o;
    o << "HTTP/1.1 " << code << " " << reason << "\r\n"
      << "Server: WSML\r\nDAV: 1,2\r\nMS-Author-Via: DAV\r\n"
      << "Content-Length: " << body.size() << "\r\n";
    if (!type.empty()) o << "Content-Type: " << type << "\r\n";
    o << extra << "\r\n" << body;
    return o.str();
}

struct ShareRoot {
    std::string name;
    fs::path host_dir;
};

std::vector<ShareRoot> share_roots() {
    std::vector<ShareRoot> out;
    std::error_code ec;
    std::string shared = core::resolve_wsm_root() + "/fs";
    fs::create_directories(shared, ec);
    out.push_back({"Shared", fs::path(shared)});
    out.push_back({"Home", fs::path(core::home_dir())});

    std::string user = core::env_str("USER");
    std::string run_media = user.empty() ? "/run/media" : ("/run/media/" + user);
    if (fs::is_directory(run_media, ec)) {
        out.push_back({"Mounts", fs::path(run_media)});
    } else if (fs::is_directory("/mnt", ec)) {
        out.push_back({"Mounts", fs::path("/mnt")});
    }
    return out;
}

struct Target {
    bool root = false;
    bool litter = false;
    fs::path path;
    std::vector<std::string> segs;
};

bool map_path(const std::string& rel, Target& t) {
    std::vector<std::string> segs;
    std::string cur;
    for (char c : rel + "/") {
        if (c == '/') {
            if (!cur.empty()) segs.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    for (const auto& s : segs) {
        if (s == "." || s == "..") return false;
        for (unsigned char c : s) {
            if (c < 0x20 || c == '\\') return false;
        }
        if (is_sensitive_linux_entry(s)) return false;
    }
    t.segs = segs;
    if (segs.empty()) {
        t.root = true;
        return true;
    }

    auto roots = share_roots();
    fs::path base;
    bool found_root = false;
    for (const auto& sr : roots) {
        if (sr.name == segs[0]) {
            base = sr.host_dir;
            found_root = true;
            break;
        }
    }
    if (!found_root) return false;

    fs::path p = base;
    for (size_t i = 1; i < segs.size(); ++i) {
        p /= segs[i];
    }
    // Verify symlink resolution cannot escape base directory
    std::error_code ec;
    fs::path canon_base = fs::weakly_canonical(base, ec);
    if (ec) return false;
    fs::path canon_p = fs::weakly_canonical(p, ec);
    if (ec) return false;
    std::string cb = canon_base.string();
    std::string cp = canon_p.string();
    if (!(cp == cb || (cp.size() > cb.size() && cp.compare(0, cb.size(), cb) == 0 && cp[cb.size()] == '/'))) {
        return false;
    }

    t.path = p;
    t.litter = segs.size() > 1 && is_mac_litter(segs.back());
    return true;
}

std::string mime_of(const fs::path& p) {
    std::string e = lower(p.extension().string());
    static const std::map<std::string, std::string> m = {
        {".txt", "text/plain"}, {".html", "text/html"}, {".htm", "text/html"}, {".css", "text/css"},
        {".js", "text/javascript"}, {".json", "application/json"}, {".png", "image/png"}, {".jpg", "image/jpeg"},
        {".jpeg", "image/jpeg"}, {".gif", "image/gif"}, {".pdf", "application/pdf"}, {".mp4", "video/mp4"},
        {".mov", "video/quicktime"}, {".mp3", "audio/mpeg"}, {".zip", "application/zip"}, {".svg", "image/svg+xml"}
    };
    auto it = m.find(e);
    return it == m.end() ? "application/octet-stream" : it->second;
}

std::string prop_entry(const std::string& href, const std::string& name, bool dir, uint64_t size, std::time_t mtime,
                       uint64_t quota_free = 0, uint64_t quota_used = 0, bool quota = false, const std::string& type = {}) {
    std::ostringstream o;
    o << "<D:response><D:href>" << xml_escape(href) << "</D:href><D:propstat><D:prop>"
      << "<D:displayname>" << xml_escape(name) << "</D:displayname>"
      << (dir ? "<D:resourcetype><D:collection/></D:resourcetype>" : "<D:resourcetype/>")
      << "<D:getlastmodified>" << http_date(mtime) << "</D:getlastmodified>"
      << "<D:creationdate>" << iso_date(mtime) << "</D:creationdate>";
    if (!dir) {
        o << "<D:getcontentlength>" << size << "</D:getcontentlength>"
          << "<D:getcontenttype>" << type << "</D:getcontenttype>"
          << "<D:getetag>\"" << std::hex << (static_cast<uint64_t>(mtime) ^ (size << 20)) << std::dec << "\"</D:getetag>";
    }
    if (quota) {
        o << "<D:quota-available-bytes>" << quota_free << "</D:quota-available-bytes>"
          << "<D:quota-used-bytes>" << quota_used << "</D:quota-used-bytes>";
    }
    o << "<D:supportedlock><D:lockentry><D:lockscope><D:exclusive/></D:lockscope><D:locktype><D:write/></D:locktype></D:lockentry></D:supportedlock>"
      << "<D:lockdiscovery/></D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>";
    return o.str();
}

std::map<std::string, std::string>& litter_store() {
    static std::map<std::string, std::string> m;
    return m;
}
std::mutex& litter_mu() {
    static std::mutex m;
    return m;
}

bool dest_target(const Request& r, const std::string& token, Target& t) {
    std::string d = r.header("destination");
    size_t scheme = d.find("://");
    if (scheme != std::string::npos) {
        size_t slash = d.find('/', scheme + 3);
        d = slash == std::string::npos ? "/" : d.substr(slash);
    }
    d = url_decode(d);
    const std::string pre = "/" + token;
    if (d.rfind(pre, 0) != 0) return false;
    return map_path(d.substr(pre.size()), t);
}

} // namespace

WebDavServer::WebDavServer(uint16_t port, std::string token) : port_(port), token_(std::move(token)) {}
WebDavServer::~WebDavServer() { stop(); }

bool WebDavServer::start(std::string& err) {
    if (running_.load()) return true;
    int s = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
    if (s < 0) { err = "socket() failed"; return false; }
    int reuse = 1;
    ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port_);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(s, reinterpret_cast<struct sockaddr*>(&a), sizeof(a)) != 0 || ::listen(s, 16) != 0) {
        err = "port " + std::to_string(port_) + " is in use";
        ::close(s);
        return false;
    }
    listen_ = s;
    running_.store(true);
    acceptor_ = std::thread(&WebDavServer::accept_loop, this);
    return true;
}

void WebDavServer::stop() {
    if (!running_.exchange(false)) return;
    if (listen_ >= 0) {
        ::shutdown(listen_, SHUT_RDWR);
        ::close(listen_);
        listen_ = -1;
    }
    if (acceptor_.joinable()) acceptor_.join();
}

void WebDavServer::accept_loop() {
    while (running_.load()) {
        int c = ::accept4(listen_, nullptr, nullptr, SOCK_CLOEXEC);
        if (c < 0) {
            if (!running_.load()) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        if (clients_.load() >= 32) {
            ::close(c);
            continue;
        }
        clients_.fetch_add(1);
        std::thread([this, c] { serve(c); clients_.fetch_sub(1); }).detach();
    }
}

void WebDavServer::serve(int s) {
    struct timeval tv{120, 0};
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    Conn c{s, {}};
    const std::string pre = "/" + token_;

    for (;;) {
        Request r;
        std::string line;
        if (!c.read_line(line)) break;
        if (line.empty()) continue;
        {
            std::istringstream rl(line);
            rl >> r.method >> r.path >> r.version;
        }
        bool bad = false;
        while (c.read_line(line) && !line.empty()) {
            size_t colon = line.find(':');
            if (colon == std::string::npos) { bad = true; continue; }
            std::string v = line.substr(colon + 1);
            while (!v.empty() && v.front() == ' ') v.erase(0, 1);
            r.h[lower(line.substr(0, colon))] = v;
        }
        if (bad || r.method.empty()) break;
        const bool close_after = lower(r.header("connection")) == "close";
        const bool chunked = lower(r.header("transfer-encoding")).find("chunked") != std::string::npos;
        const uint64_t clen = std::strtoull(r.header("content-length").c_str(), nullptr, 10);

        std::string small_body;
        auto collect = [&](const char* p, size_t n) {
            if (small_body.size() < (1u << 20)) small_body.append(p, n);
            return true;
        };
        auto drain = [&] { return chunked ? c.read_chunked(collect) : c.read_body(clen, collect); };

        std::string path = r.path;
        size_t q = path.find('?');
        if (q != std::string::npos) path.erase(q);
        path = url_decode(path);
        Target t;
        bool ok_path = path.rfind(pre, 0) == 0 && (path.size() == pre.size() || path[pre.size()] == '/') &&
                       map_path(path.substr(pre.size()), t);
        std::string out;

        if (!enabled_.load() || !ok_path) {
            drain();
            out = response(!enabled_.load() ? 403 : 404, !enabled_.load() ? "Forbidden" : "Not Found");
            send_all(s, out);
            break;
        }
        std::string href = pre + "/";
        for (size_t i = 0; i < t.segs.size(); ++i) {
            href += url_encode_segment(t.segs[i]) + (i + 1 < t.segs.size() ? "/" : "");
        }
        std::error_code ec;

        if (t.litter) {
            const std::string key = t.path.string();
            auto& store = litter_store();
            std::unique_lock<std::mutex> lk(litter_mu());
            auto it = store.find(key);
            if (r.method == "PUT") {
                std::string data;
                lk.unlock();
                auto keep = [&](const char* p, size_t n) {
                    if (data.size() < (1u << 20)) data.append(p, n);
                    return true;
                };
                if (!(chunked ? c.read_chunked(keep) : c.read_body(clen, keep))) break;
                lk.lock();
                bool existed = store.count(key) != 0;
                if (store.size() < 20000) store[key] = std::move(data);
                out = existed ? response(204, "No Content") : response(201, "Created");
            } else {
                drain();
                if (r.method == "DELETE") {
                    if (it != store.end()) store.erase(it);
                    out = response(204, "No Content");
                } else if (r.method == "LOCK" || r.method == "UNLOCK" || r.method == "PROPPATCH" || r.method == "OPTIONS") {
                    out = r.method == "UNLOCK" ? response(204, "No Content") : response(200, "OK", {}, {},
                          r.method == "LOCK" ? "Lock-Token: <opaquelocktoken:wsml-litter>\r\n" : "");
                } else if (it == store.end()) {
                    out = response(404, "Not Found");
                } else if (r.method == "PROPFIND") {
                    out = response(207, "Multi-Status",
                                   "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">" +
                                   prop_entry(href, t.segs.back(), false, it->second.size(), std::time(nullptr), 0, 0, false,
                                              "application/octet-stream") + "</D:multistatus>",
                                   "application/xml; charset=utf-8");
                } else if (r.method == "GET" || r.method == "HEAD") {
                    out = response(200, "OK", r.method == "GET" ? it->second : std::string(), "application/octet-stream");
                } else if (r.method == "MOVE" || r.method == "COPY") {
                    Target d;
                    if (dest_target(r, token_, d) && d.litter) {
                        std::string v = it->second;
                        if (r.method == "MOVE") store.erase(it);
                        store[d.path.string()] = std::move(v);
                    }
                    out = response(201, "Created");
                } else {
                    out = response(405, "Method Not Allowed");
                }
            }
            if (!send_all(s, out) || close_after) break;
            continue;
        }

        const bool exists = t.root || fs::exists(t.path, ec);
        const bool is_dir = t.root || (exists && fs::is_directory(t.path, ec));

        if (r.method == "OPTIONS") {
            drain();
            out = response(200, "OK", {}, {},
                           "Allow: OPTIONS, GET, HEAD, PUT, DELETE, MKCOL, COPY, MOVE, PROPFIND, PROPPATCH, LOCK, UNLOCK\r\n");
        } else if (r.method == "PROPFIND") {
            drain();
            if (!exists) {
                out = response(404, "Not Found");
            } else {
                std::string depth = r.header("depth");
                bool children = is_dir && depth != "0";
                std::string body = "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">";
                if (t.root) {
                    body += prop_entry(pre + "/", "Linux", true, 0, std::time(nullptr));
                    if (children) {
                        for (const auto& sr : share_roots()) {
                            auto sp = fs::space(sr.host_dir, ec);
                            uint64_t fr = ec ? 0 : sp.available;
                            uint64_t used = ec ? 0 : (sp.capacity > sp.available ? sp.capacity - sp.available : 0);
                            body += prop_entry(pre + "/" + sr.name + "/", sr.name, true, 0, std::time(nullptr), fr, used, !ec);
                        }
                    }
                } else {
                    std::string self_href = href + (is_dir ? "/" : "");
                    std::string name = t.segs.size() == 1 ? t.segs[0] : t.segs.back();
                    uint64_t sz = is_dir ? 0 : fs::file_size(t.path, ec);
                    std::time_t mt = to_time_t(fs::last_write_time(t.path, ec));
                    if (t.segs.size() == 1) {
                        auto sp = fs::space(t.path, ec);
                        uint64_t fr = ec ? 0 : sp.available;
                        uint64_t used = ec ? 0 : (sp.capacity > sp.available ? sp.capacity - sp.available : 0);
                        body += prop_entry(self_href, name, true, 0, mt, fr, used, !ec);
                    } else {
                        body += prop_entry(self_href, name, is_dir, sz, mt, 0, 0, false, mime_of(t.path));
                    }
                    if (children) {
                        for (auto it = fs::directory_iterator(t.path, fs::directory_options::skip_permission_denied, ec);
                             !ec && it != fs::directory_iterator(); it.increment(ec)) {
                            std::string n = it->path().filename().string();
                            if (is_sensitive_linux_entry(n) || is_mac_litter(n)) continue;
                            std::error_code e2;
                            bool d = it->is_directory(e2);
                            if (e2) continue;
                            uint64_t fsz = d ? 0 : it->file_size(e2);
                            if (e2) continue;
                            std::time_t m = to_time_t(it->last_write_time(e2));
                            body += prop_entry(href + "/" + url_encode_segment(n) + (d ? "/" : ""), n, d, fsz, m,
                                               0, 0, false, d ? std::string() : mime_of(it->path()));
                        }
                    }
                }
                body += "</D:multistatus>";
                out = response(207, "Multi-Status", body, "application/xml; charset=utf-8");
            }
        } else if (r.method == "GET" || r.method == "HEAD") {
            drain();
            if (!exists) {
                out = response(404, "Not Found");
            } else if (is_dir) {
                out = response(200, "OK", "<html><body>WSML: Linux files for macOS.</body></html>", "text/html");
            } else {
                uint64_t size = fs::file_size(t.path, ec);
                uint64_t from = 0, to_ = size ? size - 1 : 0;
                bool ranged = false;
                std::string range = r.header("range");
                if (range.rfind("bytes=", 0) == 0 && size) {
                    std::string spec = range.substr(6);
                    size_t dash = spec.find('-');
                    if (dash != std::string::npos) {
                        std::string a = spec.substr(0, dash), b = spec.substr(dash + 1);
                        if (a.empty()) {
                            uint64_t n = std::strtoull(b.c_str(), nullptr, 10);
                            from = n >= size ? 0 : size - n;
                        } else {
                            from = std::strtoull(a.c_str(), nullptr, 10);
                            if (!b.empty()) to_ = std::min<uint64_t>(std::strtoull(b.c_str(), nullptr, 10), size - 1);
                        }
                        ranged = from <= to_ && from < size;
                    }
                }
                uint64_t len = size ? (to_ - from + 1) : 0;
                std::ostringstream hd;
                hd << "HTTP/1.1 " << (ranged ? "206 Partial Content" : "200 OK") << "\r\nServer: WSML\r\nAccept-Ranges: bytes\r\n"
                   << "Content-Type: " << mime_of(t.path) << "\r\nContent-Length: " << len << "\r\n"
                   << "Last-Modified: " << http_date(to_time_t(fs::last_write_time(t.path, ec))) << "\r\n";
                if (ranged) hd << "Content-Range: bytes " << from << "-" << to_ << "/" << size << "\r\n";
                hd << "\r\n";
                const bool has_body = r.method == "GET" && len != 0;
                const std::string header = hd.str();
                // Let TCP send a short file or range with its response headers.
                if (!send_all(s, header.data(), header.size(), has_body ? MSG_MORE : 0)) break;
                if (has_body) {
                    std::ifstream f(t.path, std::ios::binary);
                    f.seekg(static_cast<std::streamoff>(from));
                    std::vector<char> b(static_cast<size_t>(std::min<uint64_t>(len, 1u << 20)));
                    uint64_t left = len;
                    bool okw = true;
                    while (left && f && okw) {
                        f.read(b.data(), static_cast<std::streamsize>(std::min<uint64_t>(left, b.size())));
                        std::streamsize got = f.gcount();
                        if (got <= 0) break;
                        okw = send_all(s, b.data(), static_cast<size_t>(got));
                        left -= static_cast<uint64_t>(got);
                    }
                    if (!okw || left) break;
                }
                if (close_after) break;
                continue;
            }
        } else if (r.method == "PUT") {
            if (t.root || t.segs.size() < 2) {
                drain(); out = response(403, "Forbidden");
            } else if (!fs::is_directory(t.path.parent_path(), ec)) {
                drain(); out = response(409, "Conflict");
            } else {
                const bool existed = exists;
                std::ofstream f(t.path, std::ios::binary | std::ios::trunc);
                auto write = [&](const char* p, size_t n) { f.write(p, static_cast<std::streamsize>(n)); return true; };
                bool got = chunked ? c.read_chunked(write) : c.read_body(clen, write);
                bool wrote = static_cast<bool>(f);
                f.close();
                if (!got) break;
                out = !wrote ? response(403, "Forbidden") : existed ? response(204, "No Content") : response(201, "Created");
            }
        } else if (r.method == "DELETE") {
            drain();
            if (t.root || t.segs.size() < 2) out = response(403, "Forbidden");
            else if (!exists) out = response(404, "Not Found");
            else { fs::remove_all(t.path, ec); out = ec ? response(403, "Forbidden") : response(204, "No Content"); }
        } else if (r.method == "MKCOL") {
            drain();
            if (t.root || t.segs.size() < 2) out = response(403, "Forbidden");
            else if (exists) out = response(405, "Method Not Allowed");
            else if (!fs::is_directory(t.path.parent_path(), ec)) out = response(409, "Conflict");
            else out = fs::create_directory(t.path, ec) ? response(201, "Created") : response(403, "Forbidden");
        } else if (r.method == "MOVE" || r.method == "COPY") {
            drain();
            Target d;
            bool overwrite = lower(r.header("overwrite")) != "f";
            if (t.root || t.segs.size() < 2 || !dest_target(r, token_, d) || d.root || d.segs.size() < 2) {
                out = response(403, "Forbidden");
            } else if (!exists) {
                out = response(404, "Not Found");
            } else {
                bool dest_existed = fs::exists(d.path, ec);
                if (dest_existed && !overwrite) {
                    out = response(412, "Precondition Failed");
                } else {
                    if (dest_existed) fs::remove_all(d.path, ec);
                    ec.clear();
                    if (r.method == "MOVE") fs::rename(t.path, d.path, ec);
                    else fs::copy(t.path, d.path, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
                    out = ec ? response(409, "Conflict") : dest_existed ? response(204, "No Content") : response(201, "Created");
                }
            }
        } else if (r.method == "PROPPATCH") {
            drain();
            std::string body = "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\"><D:response><D:href>" +
                               xml_escape(href) + "</D:href><D:propstat><D:prop/><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response></D:multistatus>";
            out = response(207, "Multi-Status", body, "application/xml; charset=utf-8");
        } else if (r.method == "LOCK") {
            drain();
            auto now = static_cast<unsigned long>(std::time(nullptr));
            char tok[64];
            std::snprintf(tok, sizeof(tok), "opaquelocktoken:wsml-%08lx-%08lx",
                          now, static_cast<unsigned long>(reinterpret_cast<uintptr_t>(&c) & 0xffffffff));
            std::string body = std::string("<?xml version=\"1.0\" encoding=\"utf-8\"?><D:prop xmlns:D=\"DAV:\"><D:lockdiscovery><D:activelock>") +
                               "<D:locktype><D:write/></D:locktype><D:lockscope><D:exclusive/></D:lockscope><D:depth>0</D:depth>" +
                               "<D:timeout>Second-3600</D:timeout><D:locktoken><D:href>" + tok + "</D:href></D:locktoken>" +
                               "</D:activelock></D:lockdiscovery></D:prop>";
            if (!exists && !t.root && t.segs.size() >= 2 && fs::is_directory(t.path.parent_path(), ec)) {
                std::ofstream(t.path, std::ios::binary | std::ios::app);
            }
            out = response(200, "OK", body, "application/xml; charset=utf-8", std::string("Lock-Token: <") + tok + ">\r\n");
        } else if (r.method == "UNLOCK") {
            drain();
            out = response(204, "No Content");
        } else {
            drain();
            out = response(405, "Method Not Allowed");
        }
        if (const char* lg = std::getenv("WSML_SHARE_LOG")) {
            std::ofstream(lg, std::ios::app) << r.method << " " << path.substr(pre.size()) << " -> " << out.substr(9, 3)
                                             << " depth=" << r.header("depth") << "\n";
        }
        if (!send_all(s, out) || close_after) break;
    }
    ::close(s);
}

} // namespace wsm::runtime
