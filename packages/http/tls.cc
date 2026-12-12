#include "tls.h"

#include "crypto.h"

#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <vector>

namespace tls {
namespace {

void append_u8(std::vector<uint8_t>& b, uint8_t v) { b.push_back(v); }

void append_u16(std::vector<uint8_t>& b, uint16_t v) {
  b.push_back((uint8_t)(v >> 8));
  b.push_back((uint8_t)v);
}

void append_u24(std::vector<uint8_t>& b, uint32_t v) {
  b.push_back((uint8_t)(v >> 16));
  b.push_back((uint8_t)(v >> 8));
  b.push_back((uint8_t)v);
}

void append_bytes(std::vector<uint8_t>& b, const uint8_t* p, size_t n) {
  b.insert(b.end(), p, p + n);
}

bool expand_label(const uint8_t secret[32], const char* label, const uint8_t* ctx, size_t ctx_len,
                  uint8_t* out, size_t out_len) {
  std::string full = std::string("tls13 ") + label;
  if (full.size() > 255 || ctx_len > 255 || out_len > 65535) return false;
  std::vector<uint8_t> info;
  append_u16(info, (uint16_t)out_len);
  append_u8(info, (uint8_t)full.size());
  info.insert(info.end(), full.begin(), full.end());
  append_u8(info, (uint8_t)ctx_len);
  if (ctx_len) append_bytes(info, ctx, ctx_len);
  crypto::hkdf_expand(secret, 32, info.data(), info.size(), out, out_len);
  return true;
}

struct Dir {
  uint8_t key[16]{};
  uint8_t iv[12]{};
  uint64_t seq = 0;
  bool on = false;
};

bool install(Dir& d, const uint8_t secret[32]) {
  if (!expand_label(secret, "key", nullptr, 0, d.key, 16)) return false;
  if (!expand_label(secret, "iv", nullptr, 0, d.iv, 12)) return false;
  d.seq = 0;
  d.on = true;
  return true;
}

void make_nonce(const Dir& d, uint8_t nonce[12]) {
  memcpy(nonce, d.iv, 12);
  for (int i = 0; i < 8; ++i) nonce[4 + i] ^= (uint8_t)(d.seq >> (56 - 8 * i));
}

struct Reader {
  const uint8_t* p = nullptr;
  const uint8_t* end = nullptr;
  bool ok = true;

  size_t left() const { return (size_t)(end - p); }
  void fail() {
    ok = false;
    p = end;
  }
  bool u8(uint8_t& o) {
    if (!ok || left() < 1) {
      fail();
      return false;
    }
    o = *p++;
    return true;
  }
  bool len(size_t& n) {
    uint8_t b;
    if (!u8(b)) return false;
    if ((b & 0x80) == 0) {
      n = b;
      return true;
    }
    size_t nbytes = b & 0x7f;
    if (nbytes == 0 || nbytes > 3) {
      fail();
      return false;
    }
    n = 0;
    for (size_t i = 0; i < nbytes; ++i) {
      uint8_t x;
      if (!u8(x)) return false;
      n = (n << 8) | x;
    }
    return true;
  }
  bool tlv(uint8_t expect, Reader& body) {
    uint8_t tag;
    if (!u8(tag) || tag != expect) {
      fail();
      return false;
    }
    size_t n;
    if (!len(n) || left() < n) {
      fail();
      return false;
    }
    body.p = p;
    body.end = p + n;
    body.ok = true;
    p += n;
    return true;
  }
  bool skip() {
    uint8_t tag;
    if (!u8(tag)) return false;
    if ((tag & 0x1f) == 0x1f) {
      fail();
      return false;
    }
    size_t n;
    if (!len(n) || left() < n) {
      fail();
      return false;
    }
    p += n;
    return true;
  }
};

bool oid_is(const std::vector<uint8_t>& o, const uint8_t* p, size_t n) {
  return o.size() == n && memcmp(o.data(), p, n) == 0;
}

const uint8_t kRsaEnc[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01};
const uint8_t kRsaSha256[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b};
const uint8_t kRsaPss[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0a};
const uint8_t kEcPub[] = {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01};
const uint8_t kP256[] = {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07};
const uint8_t kEcdsaSha256[] = {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02};
const uint8_t kSan[] = {0x55, 0x1d, 0x11};
const uint8_t kBasic[] = {0x55, 0x1d, 0x13};
const uint8_t kCn[] = {0x55, 0x04, 0x03};

bool read_oid(Reader& r, std::vector<uint8_t>& oid) {
  Reader body;
  if (!r.tlv(0x06, body)) return false;
  oid.assign(body.p, body.end);
  return true;
}

bool read_integer(Reader& r, std::vector<uint8_t>& out) {
  Reader body;
  if (!r.tlv(0x02, body)) return false;
  const uint8_t* p = body.p;
  size_t n = body.left();
  if (n == 0) return false;
  if (n > 1 && p[0] == 0x00) {
    p++;
    n--;
  }
  out.assign(p, p + n);
  return true;
}

int64_t days_from_civil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

bool digits(const std::string& s, size_t at, size_t n, int& out) {
  if (at + n > s.size()) return false;
  int v = 0;
  for (size_t i = 0; i < n; ++i) {
    char c = s[at + i];
    if (c < '0' || c > '9') return false;
    v = v * 10 + (c - '0');
  }
  out = v;
  return true;
}

bool read_time(Reader& r, int64_t& out) {
  if (r.left() < 1) return false;
  uint8_t tag = r.p[0];
  Reader body;
  if (tag != 0x17 && tag != 0x18) return false;
  if (!r.tlv(tag, body)) return false;
  std::string s((const char*)body.p, body.left());
  if (s.empty() || s.back() != 'Z') return false;
  s.pop_back();
  int year = 0, month = 0, day = 0, hour = 0, min = 0, sec = 0;
  size_t at = 0;
  if (tag == 0x17) {
    if (!digits(s, 0, 2, year)) return false;
    year += year >= 50 ? 1900 : 2000;
    at = 2;
  } else {
    if (!digits(s, 0, 4, year)) return false;
    at = 4;
  }
  if (!digits(s, at, 2, month) || !digits(s, at + 2, 2, day) || !digits(s, at + 4, 2, hour) ||
      !digits(s, at + 6, 2, min) || !digits(s, at + 8, 2, sec)) {
    return false;
  }
  if (month < 1 || month > 12 || day < 1 || day > 31) return false;
  out = days_from_civil(year, (unsigned)month, (unsigned)day) * 86400 + hour * 3600 + min * 60 +
        sec;
  return true;
}

struct Cert {
  std::vector<uint8_t> tbs;
  std::vector<uint8_t> subject;
  std::vector<uint8_t> issuer;
  std::vector<uint8_t> sig_oid;
  std::vector<uint8_t> sig;
  std::vector<uint8_t> spki_oid;
  std::vector<uint8_t> n, e;
  uint8_t ec_x[32]{};
  uint8_t ec_y[32]{};
  bool is_rsa = false;
  bool is_p256 = false;
  bool ca = false;
  bool saw_bc = false;
  int64_t not_before = 0;
  int64_t not_after = 0;
  std::vector<std::string> dns;
  std::vector<std::vector<uint8_t>> ips;
  std::vector<std::string> cns;
};

void collect_cn(Reader subject, Cert& c) {
  while (subject.ok && subject.left()) {
    Reader rdn;
    if (!subject.tlv(0x31, rdn)) return;
    while (rdn.ok && rdn.left()) {
      Reader atv;
      if (!rdn.tlv(0x30, atv)) return;
      std::vector<uint8_t> oid;
      if (!read_oid(atv, oid) || atv.left() < 1) return;
      uint8_t tag = atv.p[0];
      Reader val;
      if (!atv.tlv(tag, val)) return;
      if (oid_is(oid, kCn, sizeof(kCn))) {
        std::string cn((const char*)val.p, val.left());
        if (cn.find('\0') == std::string::npos) c.cns.push_back(cn);
      }
    }
  }
}

bool parse_san(Reader oct, Cert& c) {
  Reader seq;
  if (!oct.tlv(0x30, seq)) return false;
  while (seq.ok && seq.left()) {
    uint8_t tag = seq.p[0];
    Reader name;
    if (!seq.tlv(tag, name)) return false;
    if (tag == 0x82) {
      std::string dns((const char*)name.p, name.left());
      if (dns.find('\0') != std::string::npos) return false;
      c.dns.push_back(dns);
    } else if (tag == 0x87) {
      c.ips.emplace_back(name.p, name.end);
    }
  }
  return seq.ok;
}

bool parse_basic(Reader oct, Cert& c) {
  Reader seq;
  if (!oct.tlv(0x30, seq)) return false;
  c.saw_bc = true;
  c.ca = false;
  if (seq.left() && seq.p[0] == 0x01) {
    Reader b;
    if (!seq.tlv(0x01, b) || b.left() < 1) return false;
    c.ca = b.p[0] != 0;
  }
  return true;
}

bool parse_spki(Reader spki, Cert& c, std::string& err) {
  Reader alg;
  if (!spki.tlv(0x30, alg) || !read_oid(alg, c.spki_oid)) {
    err = "bad subject public key";
    return false;
  }
  std::vector<uint8_t> param(alg.p, alg.end);
  Reader bits;
  if (!spki.tlv(0x03, bits) || bits.left() < 1 || bits.p[0] != 0) {
    err = "bad subject public key";
    return false;
  }
  const uint8_t* key = bits.p + 1;
  size_t key_len = bits.left() - 1;
  if (oid_is(c.spki_oid, kEcPub, sizeof(kEcPub))) {
    Reader pr{param.data(), param.data() + param.size(), true};
    std::vector<uint8_t> curve;
    if (!read_oid(pr, curve) || !oid_is(curve, kP256, sizeof(kP256))) {
      err = "only P-256 keys are supported";
      return false;
    }
    if (key_len != 65 || key[0] != 0x04) {
      err = "EC point is not uncompressed P-256";
      return false;
    }
    memcpy(c.ec_x, key + 1, 32);
    memcpy(c.ec_y, key + 33, 32);
    c.is_p256 = true;
    return true;
  }
  if (oid_is(c.spki_oid, kRsaEnc, sizeof(kRsaEnc))) {
    Reader kr{key, key + key_len, true};
    Reader seq;
    if (!kr.tlv(0x30, seq) || !read_integer(seq, c.n) || !read_integer(seq, c.e)) {
      err = "bad RSA public key";
      return false;
    }
    c.is_rsa = true;
    return true;
  }
  err = "unsupported public key";
  return false;
}

bool parse_tbs(Reader tbs, Cert& c, std::string& err) {
  if (tbs.left() && tbs.p[0] == 0xa0) {
    Reader ver;
    if (!tbs.tlv(0xa0, ver)) {
      err = "bad certificate version";
      return false;
    }
  }
  Reader skip;
  if (!tbs.tlv(0x02, skip) || !tbs.tlv(0x30, skip)) {
    err = "bad certificate";
    return false;
  }
  const uint8_t* issuer_at = tbs.p;
  Reader issuer;
  if (!tbs.tlv(0x30, issuer)) {
    err = "bad certificate issuer";
    return false;
  }
  c.issuer.assign(issuer_at, tbs.p);
  Reader validity;
  if (!tbs.tlv(0x30, validity) || !read_time(validity, c.not_before) ||
      !read_time(validity, c.not_after) || validity.left() != 0) {
    err = "bad certificate validity";
    return false;
  }
  const uint8_t* sub_at = tbs.p;
  Reader subject;
  if (!tbs.tlv(0x30, subject)) {
    err = "bad certificate subject";
    return false;
  }
  c.subject.assign(sub_at, tbs.p);
  collect_cn(subject, c);
  Reader spki;
  if (!tbs.tlv(0x30, spki) || !parse_spki(spki, c, err)) return false;
  while (tbs.ok && tbs.left()) {
    if (tbs.p[0] == 0xa3) {
      Reader wrap, exts;
      if (!tbs.tlv(0xa3, wrap) || !wrap.tlv(0x30, exts)) {
        err = "bad certificate extensions";
        return false;
      }
      while (exts.ok && exts.left()) {
        Reader ext;
        std::vector<uint8_t> oid;
        if (!exts.tlv(0x30, ext) || !read_oid(ext, oid)) {
          err = "bad certificate extension";
          return false;
        }
        if (ext.left() && ext.p[0] == 0x01) {
          Reader crit;
          if (!ext.tlv(0x01, crit)) return false;
        }
        Reader oct;
        if (!ext.tlv(0x04, oct)) {
          err = "bad certificate extension";
          return false;
        }
        if (oid_is(oid, kSan, sizeof(kSan))) {
          if (!parse_san(oct, c)) {
            err = "bad subject alternative name";
            return false;
          }
        } else if (oid_is(oid, kBasic, sizeof(kBasic))) {
          if (!parse_basic(oct, c)) {
            err = "bad basic constraints";
            return false;
          }
        }
      }
    } else if (!tbs.skip()) {
      err = "bad certificate";
      return false;
    }
  }
  if (!tbs.ok) {
    err = "bad certificate";
    return false;
  }
  return true;
}

bool parse_cert(const uint8_t* der, size_t n, Cert& c, std::string& err) {
  Reader in{der, der + n, true};
  Reader seq;
  if (!in.tlv(0x30, seq) || in.left() != 0) {
    err = "certificate is not a DER sequence";
    return false;
  }
  const uint8_t* tbs_at = seq.p;
  Reader tbs;
  if (!seq.tlv(0x30, tbs)) {
    err = "missing tbsCertificate";
    return false;
  }
  c.tbs.assign(tbs_at, seq.p);
  Reader alg, bits;
  if (!seq.tlv(0x30, alg) || !read_oid(alg, c.sig_oid) || !seq.tlv(0x03, bits) || bits.left() < 1 ||
      bits.p[0] != 0) {
    err = "bad certificate signature";
    return false;
  }
  c.sig.assign(bits.p + 1, bits.end);
  if (seq.left() != 0 || !parse_tbs(tbs, c, err)) return false;
  return true;
}

int b64_val(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

bool b64_decode(std::string_view in, std::vector<uint8_t>& out) {
  uint32_t acc = 0;
  int bits = 0;
  for (char c : in) {
    if (c == '=') break;
    int v = b64_val(c);
    if (v < 0) return false;
    acc = (acc << 6) | (uint32_t)v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back((uint8_t)((acc >> bits) & 0xff));
    }
  }
  return true;
}

bool unusable_anchor(const std::string& err) {
  return err == "only P-256 keys are supported" || err == "unsupported public key" ||
         err == "EC point is not uncompressed P-256";
}

bool pem_certs(std::string_view pem, std::vector<Cert>& out, std::string& err) {
  const std::string begin = "-----BEGIN CERTIFICATE-----";
  const std::string endm = "-----END CERTIFICATE-----";
  size_t i = 0;
  int skipped = 0;
  while (i < pem.size()) {
    size_t b = pem.find(begin, i);
    if (b == std::string_view::npos) break;
    size_t e = pem.find(endm, b);
    if (e == std::string_view::npos) {
      err = "truncated PEM certificate";
      return false;
    }
    std::string b64;
    for (size_t k = b + begin.size(); k < e; ++k) {
      char c = pem[k];
      if (c == ' ' || c == '\n' || c == '\r' || c == '\t') continue;
      b64.push_back(c);
    }
    std::vector<uint8_t> der;
    if (!b64_decode(b64, der)) {
      err = "bad PEM base64";
      return false;
    }
    Cert c;
    std::string one;
    if (!parse_cert(der.data(), der.size(), c, one)) {
      /* A trust bundle mixes algorithms. Keep the anchors this client can use. */
      if (unusable_anchor(one)) {
        skipped++;
        i = e + endm.size();
        continue;
      }
      err = one;
      return false;
    }
    out.push_back(std::move(c));
    i = e + endm.size();
  }
  if (out.empty() && skipped > 0) {
    err = "no usable trust anchor";
    return false;
  }
  return true;
}

bool ecdsa_rs(const std::vector<uint8_t>& sig, uint8_t r[32], uint8_t s[32]) {
  Reader in{sig.data(), sig.data() + sig.size(), true};
  Reader seq;
  std::vector<uint8_t> rb, sb;
  if (!in.tlv(0x30, seq) || !read_integer(seq, rb) || !read_integer(seq, sb)) return false;
  if (rb.empty() || sb.empty() || rb.size() > 32 || sb.size() > 32) return false;
  memset(r, 0, 32);
  memset(s, 0, 32);
  memcpy(r + 32 - rb.size(), rb.data(), rb.size());
  memcpy(s + 32 - sb.size(), sb.data(), sb.size());
  return true;
}

bool signed_by(const Cert& child, const Cert& issuer, std::string& err) {
  uint8_t hash[32];
  crypto::sha256(child.tbs.data(), child.tbs.size(), hash);
  if (oid_is(child.sig_oid, kEcdsaSha256, sizeof(kEcdsaSha256))) {
    if (!issuer.is_p256) return false;
    uint8_t r[32], s[32];
    if (!ecdsa_rs(child.sig, r, s) ||
        !crypto::p256_ecdsa_verify(issuer.ec_x, issuer.ec_y, hash, r, s)) {
      err = "certificate signature rejected";
      return false;
    }
    return true;
  }
  if (!issuer.is_rsa) return false;
  bool ok = false;
  if (oid_is(child.sig_oid, kRsaSha256, sizeof(kRsaSha256))) {
    ok = crypto::rsa_pkcs1_sha256_verify(issuer.n.data(), issuer.n.size(), issuer.e.data(),
                                        issuer.e.size(), hash, child.sig.data(), child.sig.size());
  } else if (oid_is(child.sig_oid, kRsaPss, sizeof(kRsaPss))) {
    ok = crypto::rsa_pss_sha256_verify(issuer.n.data(), issuer.n.size(), issuer.e.data(),
                                      issuer.e.size(), hash, child.sig.data(), child.sig.size());
  } else {
    err = "unsupported certificate signature";
    return false;
  }
  if (!ok) err = "certificate signature rejected";
  return ok;
}

bool current(const Cert& c) {
  time_t now = time(nullptr);
  if (now < 0) return false;
  return (int64_t)now >= c.not_before && (int64_t)now <= c.not_after;
}

bool verify_chain(const std::vector<Cert>& chain, const std::vector<Cert>& trust, std::string& err) {
  if (chain.empty()) {
    err = "empty certificate chain";
    return false;
  }
  if (trust.empty()) {
    err = "https needs a trust anchor";
    return false;
  }
  for (size_t i = 0; i + 1 < chain.size(); ++i) {
    if (!current(chain[i])) {
      err = "certificate is outside its validity";
      return false;
    }
    if (!chain[i + 1].saw_bc || !chain[i + 1].ca) {
      err = "issuer is not a CA";
      return false;
    }
    if (!signed_by(chain[i], chain[i + 1], err)) return false;
  }
  if (!current(chain.back())) {
    err = "certificate is outside its validity";
    return false;
  }
  std::string last = "certificate is not signed by a trusted anchor";
  for (const Cert& anchor : trust) {
    std::string one;
    if (signed_by(chain.back(), anchor, one)) return true;
    if (!one.empty()) last = one;
  }
  err = last;
  return false;
}

std::string lower_ascii(std::string_view s) {
  std::string o(s);
  for (char& c : o) {
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
  }
  return o;
}

bool dns_match(std::string_view host_in, std::string_view pat_in) {
  std::string host = lower_ascii(host_in);
  std::string pattern = lower_ascii(pat_in);
  if (pattern.size() >= 2 && pattern[0] == '*' && pattern[1] == '.') {
    std::string rest = pattern.substr(2);
    size_t dot = host.find('.');
    if (dot == std::string_view::npos || dot == 0) return false;
    return host.substr(dot + 1) == rest;
  }
  return host == pattern;
}

bool host_matches(const Cert& leaf, std::string_view host) {
  uint8_t ip4[4];
  uint8_t ip6[16];
  bool v4 = inet_pton(AF_INET, std::string(host).c_str(), ip4) == 1;
  bool v6 = inet_pton(AF_INET6, std::string(host).c_str(), ip6) == 1;
  if (v4 || v6) {
    const uint8_t* want = v4 ? ip4 : ip6;
    size_t n = v4 ? 4 : 16;
    for (const auto& ip : leaf.ips) {
      if (ip.size() == n && memcmp(ip.data(), want, n) == 0) return true;
    }
    return false;
  }
  if (!leaf.dns.empty()) {
    for (const std::string& name : leaf.dns) {
      if (dns_match(host, name)) return true;
    }
    return false;
  }
  for (const std::string& cn : leaf.cns) {
    if (dns_match(host, cn)) return true;
  }
  return false;
}

std::string alert_text(uint8_t desc) {
  const char* name = "alert";
  switch (desc) {
    case 0:
      name = "close notify";
      break;
    case 40:
      name = "handshake failure";
      break;
    case 42:
      name = "bad certificate";
      break;
    case 43:
      name = "unsupported certificate";
      break;
    case 44:
      name = "certificate revoked";
      break;
    case 45:
      name = "certificate expired";
      break;
    case 47:
      name = "illegal parameter";
      break;
    case 48:
      name = "unknown ca";
      break;
    case 50:
      name = "decode error";
      break;
    case 70:
      name = "protocol version";
      break;
    case 71:
      name = "insufficient security";
      break;
    case 80:
      name = "internal error";
      break;
    case 109:
      name = "missing extension";
      break;
    case 112:
      name = "unrecognized name";
      break;
    case 116:
      name = "certificate required";
      break;
    default:
      break;
  }
  return std::string("tls ") + name + " (" + std::to_string(desc) + ")";
}

bool take(const std::vector<uint8_t>& b, size_t& i, size_t n, const uint8_t*& p) {
  if (i + n > b.size()) return false;
  p = b.data() + i;
  i += n;
  return true;
}

bool u8_at(const std::vector<uint8_t>& b, size_t& i, uint8_t& o) {
  const uint8_t* p;
  if (!take(b, i, 1, p)) return false;
  o = p[0];
  return true;
}

bool u16_at(const std::vector<uint8_t>& b, size_t& i, uint16_t& o) {
  const uint8_t* p;
  if (!take(b, i, 2, p)) return false;
  o = (uint16_t)((p[0] << 8) | p[1]);
  return true;
}

bool u24_at(const std::vector<uint8_t>& b, size_t& i, uint32_t& o) {
  const uint8_t* p;
  if (!take(b, i, 3, p)) return false;
  o = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
  return true;
}

const uint8_t kHrr[32] = {0xcf, 0x21, 0xad, 0x74, 0xe5, 0x9a, 0x61, 0x11, 0xbe, 0x1d, 0x8c,
                          0x02, 0x1e, 0x65, 0xb8, 0x91, 0xc2, 0xa2, 0x11, 0x16, 0x7a, 0xbb,
                          0x8c, 0x5e, 0x07, 0x9e, 0x09, 0xe2, 0xc8, 0xa8, 0x33, 0x9c};

bool parse_server_hello(const std::vector<uint8_t>& body, uint8_t pub[32], std::string& err) {
  size_t i = 0;
  const uint8_t* p;
  if (!take(body, i, 34, p)) {
    err = "short server hello";
    return false;
  }
  if (p[0] != 0x03 || p[1] != 0x03) {
    err = "server hello legacy version is not 0x0303";
    return false;
  }
  if (memcmp(p + 2, kHrr, 32) == 0) {
    err = "server asked to retry the handshake";
    return false;
  }
  uint8_t sid = 0;
  if (!u8_at(body, i, sid) || !take(body, i, sid, p)) {
    err = "bad server hello session id";
    return false;
  }
  uint16_t cipher = 0;
  uint8_t comp = 0;
  if (!u16_at(body, i, cipher) || !u8_at(body, i, comp)) {
    err = "short server hello";
    return false;
  }
  if (cipher != 0x1301) {
    err = "server chose a cipher other than TLS_AES_128_GCM_SHA256";
    return false;
  }
  if (comp != 0) {
    err = "server offered compression";
    return false;
  }
  uint16_t ext_len = 0;
  if (!u16_at(body, i, ext_len) || i + ext_len != body.size()) {
    err = "bad server hello extensions";
    return false;
  }
  bool got_ver = false, got_share = false;
  size_t end = body.size();
  while (i + 4 <= end) {
    uint16_t et = 0, el = 0;
    if (!u16_at(body, i, et) || !u16_at(body, i, el) || i + el > end) {
      err = "bad server hello extension";
      return false;
    }
    if (et == 43) {
      if (el != 2 || body[i] != 0x03 || body[i + 1] != 0x04) {
        err = "server is not TLS 1.3";
        return false;
      }
      got_ver = true;
    } else if (et == 51) {
      if (el != 36 || body[i] != 0x00 || body[i + 1] != 0x1d || body[i + 2] != 0x00 ||
          body[i + 3] != 32) {
        err = "server key share is not X25519";
        return false;
      }
      memcpy(pub, body.data() + i + 4, 32);
      got_share = true;
    }
    i += el;
  }
  if (i != end || !got_ver || !got_share) {
    err = "server hello is missing the TLS 1.3 key share";
    return false;
  }
  return true;
}

bool parse_certificate_list(const std::vector<uint8_t>& body, std::vector<Cert>& chain,
                            std::string& err) {
  size_t i = 0;
  uint8_t ctx = 0;
  if (!u8_at(body, i, ctx)) {
    err = "bad certificate message";
    return false;
  }
  const uint8_t* skip;
  if (!take(body, i, ctx, skip)) {
    err = "bad certificate message";
    return false;
  }
  uint32_t list_len = 0;
  if (!u24_at(body, i, list_len) || i + list_len != body.size()) {
    err = "bad certificate list";
    return false;
  }
  while (i < body.size()) {
    uint32_t cert_len = 0;
    if (!u24_at(body, i, cert_len) || i + cert_len > body.size()) {
      err = "bad certificate entry";
      return false;
    }
    Cert c;
    if (!parse_cert(body.data() + i, cert_len, c, err)) return false;
    chain.push_back(std::move(c));
    i += cert_len;
    uint16_t elen = 0;
    if (!u16_at(body, i, elen) || i + elen > body.size()) {
      err = "bad certificate extensions";
      return false;
    }
    i += elen;
  }
  if (chain.empty()) {
    err = "server sent no certificate";
    return false;
  }
  return true;
}

bool verify_cert_signature(const Cert& leaf, uint16_t scheme, const uint8_t* sig, size_t sig_len,
                           const uint8_t hash[32], std::string& err) {
  if (scheme == 0x0403) {
    if (!leaf.is_p256) {
      err = "certificate verify key is not P-256";
      return false;
    }
    std::vector<uint8_t> wrapped(sig, sig + sig_len);
    uint8_t r[32], s[32];
    if (!ecdsa_rs(wrapped, r, s) || !crypto::p256_ecdsa_verify(leaf.ec_x, leaf.ec_y, hash, r, s)) {
      err = "server signature rejected";
      return false;
    }
    return true;
  }
  if (!leaf.is_rsa) {
    err = "certificate verify key is not RSA";
    return false;
  }
  bool ok = false;
  if (scheme == 0x0401) {
    ok = crypto::rsa_pkcs1_sha256_verify(leaf.n.data(), leaf.n.size(), leaf.e.data(),
                                        leaf.e.size(), hash, sig, sig_len);
  } else if (scheme == 0x0804) {
    ok = crypto::rsa_pss_sha256_verify(leaf.n.data(), leaf.n.size(), leaf.e.data(), leaf.e.size(),
                                      hash, sig, sig_len);
  } else {
    err = "unsupported signature scheme";
    return false;
  }
  if (!ok) err = "server signature rejected";
  return ok;
}

}  // namespace

struct Client::Impl {
  int fd = -1;
  Dir read_keys;
  Dir write_keys;
  std::vector<uint8_t> plain;
  size_t plain_off = 0;
  bool handshook = false;
  bool closed = false;

  bool write_raw(const uint8_t* p, size_t n, std::string& err) {
    size_t off = 0;
    while (off < n) {
      ssize_t w = ::write(fd, p + off, n - off);
      if (w < 0) {
        if (errno == EINTR) continue;
        err = "write failed";
        return false;
      }
      if (w == 0) {
        err = "write failed";
        return false;
      }
      off += (size_t)w;
    }
    return true;
  }

  bool read_full(uint8_t* p, size_t n, std::string& err) {
    size_t off = 0;
    while (off < n) {
      pollfd pfd{};
      pfd.fd = fd;
      pfd.events = POLLIN;
      int pr = poll(&pfd, 1, 30000);
      if (pr < 0) {
        if (errno == EINTR) continue;
        err = "poll failed";
        return false;
      }
      if (pr == 0) {
        err = "timed out";
        return false;
      }
      ssize_t r = ::read(fd, p + off, n - off);
      if (r < 0) {
        if (errno == EINTR) continue;
        err = "read failed";
        return false;
      }
      if (r == 0) {
        err = "connection closed";
        return false;
      }
      off += (size_t)r;
    }
    return true;
  }

  bool write_record(uint8_t type, const uint8_t* payload, size_t n, uint16_t legacy,
                    std::string& err) {
    if (n > 16384) {
      err = "record too large";
      return false;
    }
    std::vector<uint8_t> rec;
    if (!write_keys.on) {
      append_u8(rec, type);
      append_u16(rec, legacy);
      append_u16(rec, (uint16_t)n);
      append_bytes(rec, payload, n);
    } else {
      std::vector<uint8_t> inner(n + 1);
      if (n) memcpy(inner.data(), payload, n);
      inner[n] = type;
      uint8_t nonce[12];
      make_nonce(write_keys, nonce);
      std::vector<uint8_t> ct(inner.size());
      uint8_t tag[16];
      uint8_t hdr[5] = {23, 0x03, 0x03, (uint8_t)((inner.size() + 16) >> 8),
                        (uint8_t)(inner.size() + 16)};
      crypto::aes128_gcm_encrypt(write_keys.key, nonce, hdr, 5, inner.data(), inner.size(),
                                 ct.data(), tag);
      append_bytes(rec, hdr, 5);
      append_bytes(rec, ct.data(), ct.size());
      append_bytes(rec, tag, 16);
      write_keys.seq++;
    }
    return write_raw(rec.data(), rec.size(), err);
  }

  bool read_record(uint8_t& type, std::vector<uint8_t>& payload, std::string& err) {
    for (;;) {
      uint8_t hdr[5];
      if (!read_full(hdr, 5, err)) return false;
      size_t len = ((size_t)hdr[3] << 8) | hdr[4];
      if (len > 18432) {
        err = "record too large";
        return false;
      }
      std::vector<uint8_t> body(len);
      if (len && !read_full(body.data(), len, err)) return false;
      if (hdr[0] == 20 && !handshook) continue;
      if (read_keys.on) {
        if (hdr[0] != 23) {
          err = "expected an encrypted record";
          return false;
        }
        if (len < 16) {
          err = "truncated ciphertext";
          return false;
        }
        uint8_t nonce[12];
        make_nonce(read_keys, nonce);
        size_t ct_len = len - 16;
        std::vector<uint8_t> plain_rec(ct_len);
        if (!crypto::aes128_gcm_decrypt(read_keys.key, nonce, hdr, 5, body.data(), ct_len,
                                       body.data() + ct_len,
                                       ct_len ? plain_rec.data() : nullptr)) {
          err = "record authentication failed";
          return false;
        }
        read_keys.seq++;
        size_t n = plain_rec.size();
        while (n > 0 && plain_rec[n - 1] == 0) n--;
        if (n == 0) {
          err = "empty tls plaintext";
          return false;
        }
        type = plain_rec[n - 1];
        payload.assign(plain_rec.begin(), plain_rec.begin() + (n - 1));
        if (type == 21) {
          uint8_t desc = payload.size() >= 2 ? payload[1] : 0;
          if (desc == 0) {
            closed = true;
            payload.clear();
            type = 21;
            return true;
          }
          err = alert_text(desc);
          return false;
        }
        return true;
      }
      type = hdr[0];
      payload = std::move(body);
      if (type == 21) {
        uint8_t desc = payload.size() >= 2 ? payload[1] : 0;
        err = alert_text(desc);
        return false;
      }
      return true;
    }
  }

  bool next_handshake(uint8_t& type, std::vector<uint8_t>& body, std::vector<uint8_t>& raw,
                      std::vector<uint8_t>& pending, std::string& err) {
    for (;;) {
      if (pending.size() >= 4) {
        size_t len = ((size_t)pending[1] << 16) | ((size_t)pending[2] << 8) | pending[3];
        if (len > 65536) {
          err = "handshake message too large";
          return false;
        }
        if (pending.size() >= 4 + len) {
          type = pending[0];
          raw.assign(pending.begin(), pending.begin() + 4 + len);
          body.assign(raw.begin() + 4, raw.end());
          pending.erase(pending.begin(), pending.begin() + 4 + len);
          return true;
        }
      }
      uint8_t rt;
      std::vector<uint8_t> rec;
      if (!read_record(rt, rec, err)) return false;
      if (rt == 21 && closed) {
        err = "connection closed during handshake";
        return false;
      }
      if (rt != 22) {
        err = "expected a handshake record";
        return false;
      }
      pending.insert(pending.end(), rec.begin(), rec.end());
    }
  }
};

Client::Client() : impl_(new Impl) {}

Client::~Client() {
  if (impl_->handshook && !impl_->closed && impl_->write_keys.on) {
    uint8_t alert[2] = {1, 0};
    std::string ignored;
    impl_->write_record(21, alert, 2, 0x0303, ignored);
  }
  delete impl_;
}

bool Client::handshake(int fd, std::string_view hostname, std::string_view ca_pem, bool insecure,
                       std::string& err) {
  impl_->fd = fd;
  std::vector<Cert> trust;
  if (!ca_pem.empty() && !pem_certs(ca_pem, trust, err)) return false;
  if (!insecure && trust.empty()) {
    err = "https needs a trust anchor (--cacert or --ca-certificate), or -k";
    return false;
  }
  uint8_t crand[32], session[32], priv[32], pub[32];
  if (!crypto::random_bytes(crand, 32) || !crypto::random_bytes(session, 32) ||
      !crypto::random_bytes(priv, 32)) {
    err = "no random bytes";
    return false;
  }
  crypto::x25519_base(pub, priv);

  std::vector<uint8_t> exts;
  if (!hostname.empty() && hostname.size() < 65535) {
    std::vector<uint8_t> sn;
    append_u16(sn, (uint16_t)(hostname.size() + 3));
    append_u8(sn, 0);
    append_u16(sn, (uint16_t)hostname.size());
    sn.insert(sn.end(), hostname.begin(), hostname.end());
    append_u16(exts, 0);
    append_u16(exts, (uint16_t)sn.size());
    append_bytes(exts, sn.data(), sn.size());
  }
  append_u16(exts, 10);
  append_u16(exts, 4);
  append_u16(exts, 2);
  append_u16(exts, 0x001d);
  append_u16(exts, 13);
  append_u16(exts, 8);
  append_u16(exts, 6);
  append_u16(exts, 0x0403);
  append_u16(exts, 0x0804);
  append_u16(exts, 0x0401);
  append_u16(exts, 43);
  append_u16(exts, 3);
  append_u8(exts, 2);
  append_u16(exts, 0x0304);
  std::vector<uint8_t> share;
  append_u16(share, 0x001d);
  append_u16(share, 32);
  append_bytes(share, pub, 32);
  append_u16(exts, 51);
  append_u16(exts, (uint16_t)(share.size() + 2));
  append_u16(exts, (uint16_t)share.size());
  append_bytes(exts, share.data(), share.size());

  std::vector<uint8_t> hello;
  append_u16(hello, 0x0303);
  append_bytes(hello, crand, 32);
  append_u8(hello, 32);
  append_bytes(hello, session, 32);
  append_u16(hello, 2);
  append_u16(hello, 0x1301);
  append_u8(hello, 1);
  append_u8(hello, 0);
  append_u16(hello, (uint16_t)exts.size());
  append_bytes(hello, exts.data(), exts.size());

  std::vector<uint8_t> msg;
  append_u8(msg, 1);
  append_u24(msg, (uint32_t)hello.size());
  append_bytes(msg, hello.data(), hello.size());
  std::vector<uint8_t> transcript = msg;
  if (!impl_->write_record(22, msg.data(), msg.size(), 0x0301, err)) return false;

  std::vector<uint8_t> pending, body, raw;
  uint8_t hs_type = 0;
  if (!impl_->next_handshake(hs_type, body, raw, pending, err)) return false;
  if (hs_type != 2) {
    err = "expected server hello";
    return false;
  }
  uint8_t server_pub[32];
  if (!parse_server_hello(body, server_pub, err)) return false;
  transcript.insert(transcript.end(), raw.begin(), raw.end());
  uint8_t shared[32];
  crypto::x25519(shared, priv, server_pub);
  bool nonzero = false;
  for (int i = 0; i < 32; ++i) nonzero = nonzero || shared[i] != 0;
  if (!nonzero) {
    err = "x25519 shared secret is zero";
    return false;
  }
  uint8_t zeros[32] = {};
  uint8_t early[32], empty[32], derived[32], hs_secret[32], th[32];
  crypto::hkdf_extract(zeros, 32, zeros, 32, early);
  crypto::sha256(nullptr, 0, empty);
  if (!expand_label(early, "derived", empty, 32, derived, 32)) return false;
  crypto::hkdf_extract(derived, 32, shared, 32, hs_secret);
  crypto::sha256(transcript.data(), transcript.size(), th);
  uint8_t c_hs[32], s_hs[32];
  if (!expand_label(hs_secret, "c hs traffic", th, 32, c_hs, 32) ||
      !expand_label(hs_secret, "s hs traffic", th, 32, s_hs, 32) ||
      !install(impl_->read_keys, s_hs) || !install(impl_->write_keys, c_hs)) {
    err = "key schedule failed";
    return false;
  }

  bool saw_ee = false, saw_cert = false, saw_cv = false;
  std::vector<Cert> chain;
  for (;;) {
    if (!impl_->next_handshake(hs_type, body, raw, pending, err)) return false;
    if (hs_type == 8) {
      transcript.insert(transcript.end(), raw.begin(), raw.end());
      saw_ee = true;
      continue;
    }
    if (hs_type == 13) {
      err = "server requested a client certificate";
      return false;
    }
    if (hs_type == 11) {
      if (!saw_ee) {
        err = "certificate before encrypted extensions";
        return false;
      }
      transcript.insert(transcript.end(), raw.begin(), raw.end());
      if (!parse_certificate_list(body, chain, err)) return false;
      saw_cert = true;
      continue;
    }
    if (hs_type == 15) {
      if (!saw_cert) {
        err = "certificate verify before certificate";
        return false;
      }
      size_t i = 0;
      uint16_t scheme = 0, slen = 0;
      if (!u16_at(body, i, scheme) || !u16_at(body, i, slen) || i + slen != body.size()) {
        err = "bad certificate verify";
        return false;
      }
      uint8_t content[64 + 34 + 32];
      memset(content, 0x20, 64);
      memcpy(content + 64, "TLS 1.3, server CertificateVerify", 33);
      content[97] = 0;
      crypto::sha256(transcript.data(), transcript.size(), th);
      memcpy(content + 98, th, 32);
      uint8_t hashed[32];
      crypto::sha256(content, sizeof(content), hashed);
      if (!insecure) {
        if (!verify_chain(chain, trust, err)) return false;
        if (!host_matches(chain[0], hostname)) {
          err = "certificate name does not match " + std::string(hostname);
          return false;
        }
        if (!verify_cert_signature(chain[0], scheme, body.data() + i, slen, hashed, err)) {
          return false;
        }
      }
      transcript.insert(transcript.end(), raw.begin(), raw.end());
      saw_cv = true;
      continue;
    }
    if (hs_type == 20) {
      if (!saw_cv) {
        err = "finished before certificate verify";
        return false;
      }
      if (body.size() != 32) {
        err = "bad finished";
        return false;
      }
      uint8_t fin_key[32], expect[32];
      crypto::sha256(transcript.data(), transcript.size(), th);
      if (!expand_label(s_hs, "finished", nullptr, 0, fin_key, 32)) return false;
      crypto::hmac_sha256(fin_key, 32, th, 32, expect);
      uint8_t diff = 0;
      for (int k = 0; k < 32; ++k) diff |= (uint8_t)(expect[k] ^ body[k]);
      if (diff != 0) {
        err = "server finished did not match";
        return false;
      }
      transcript.insert(transcript.end(), raw.begin(), raw.end());
      break;
    }
    err = "unexpected handshake message";
    return false;
  }

  if (!expand_label(hs_secret, "derived", empty, 32, derived, 32)) return false;
  uint8_t master[32], c_ap[32], s_ap[32];
  crypto::hkdf_extract(derived, 32, zeros, 32, master);
  crypto::sha256(transcript.data(), transcript.size(), th);
  if (!expand_label(master, "c ap traffic", th, 32, c_ap, 32) ||
      !expand_label(master, "s ap traffic", th, 32, s_ap, 32)) {
    err = "key schedule failed";
    return false;
  }
  if (!install(impl_->read_keys, s_ap)) return false;
  uint8_t fin_key[32], verify[32];
  if (!expand_label(c_hs, "finished", nullptr, 0, fin_key, 32)) return false;
  crypto::hmac_sha256(fin_key, 32, th, 32, verify);
  std::vector<uint8_t> finished;
  append_u8(finished, 20);
  append_u24(finished, 32);
  append_bytes(finished, verify, 32);
  if (!impl_->write_record(22, finished.data(), finished.size(), 0x0303, err)) return false;
  if (!install(impl_->write_keys, c_ap)) return false;
  impl_->handshook = true;
  return true;
}

bool Client::write_all(const uint8_t* p, size_t n, std::string& err) {
  size_t off = 0;
  while (off < n) {
    size_t take = n - off;
    if (take > 16384) take = 16384;
    if (!impl_->write_record(23, p + off, take, 0x0303, err)) return false;
    off += take;
  }
  return true;
}

int Client::read_some(uint8_t* p, size_t n, std::string& err) {
  if (n == 0) return 0;
  if (impl_->plain_off < impl_->plain.size()) {
    size_t have = impl_->plain.size() - impl_->plain_off;
    if (have > n) have = n;
    memcpy(p, impl_->plain.data() + impl_->plain_off, have);
    impl_->plain_off += have;
    return (int)have;
  }
  impl_->plain.clear();
  impl_->plain_off = 0;
  for (;;) {
    if (impl_->closed) return 0;
    uint8_t type = 0;
    std::vector<uint8_t> rec;
    if (!impl_->read_record(type, rec, err)) return -1;
    if (type == 21) return 0;
    if (type == 23) {
      impl_->plain = std::move(rec);
      if (impl_->plain.empty()) continue;
      size_t have = impl_->plain.size();
      if (have > n) have = n;
      memcpy(p, impl_->plain.data(), have);
      impl_->plain_off = have;
      return (int)have;
    }
    if (type == 22 && rec.size() >= 4 && rec[0] == 4) continue;
    err = "unexpected tls record";
    return -1;
  }
}

}  // namespace tls
