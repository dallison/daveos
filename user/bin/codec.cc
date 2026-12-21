#include "codec.h"

#include "deflate.h"
#include "inflate.h"

#include <bzlib.h>
#include <lz4frame.h>
#include <lzma.h>
#include <zstd.h>

#include <brotli/decode.h>
#include <brotli/encode.h>

#include <cstring>

namespace codec {
namespace {

bool gzip_compress(const uint8_t* in, size_t n, std::vector<uint8_t>* out) {
  return deflate::gzip(in, n, out);
}

bool gzip_decompress(const uint8_t* in, size_t n, std::vector<uint8_t>* out) {
  out->clear();
  if (n == 0) {
    return false;
  }
  size_t pos = 0;
  while (pos < n) {
    size_t consumed = 0;
    auto member = inflate::gzip(in + pos, n - pos, &consumed);
    if (!member.ok || consumed == 0) {
      return false;
    }
    out->insert(out->end(), member.data.begin(), member.data.end());
    pos += consumed;
  }
  return true;
}

bool bzip2_compress(const uint8_t* in, size_t n, std::vector<uint8_t>* out) {
  unsigned dest_len = static_cast<unsigned>(n + n / 100 + 600);
  if (dest_len < 600) {
    dest_len = 600;
  }
  out->assign(dest_len, 0);
  int rc = BZ2_bzBuffToBuffCompress(reinterpret_cast<char*>(out->data()),
                                    &dest_len,
                                    const_cast<char*>(reinterpret_cast<const char*>(in)),
                                    static_cast<unsigned>(n), 9, 0, 30);
  if (rc != BZ_OK) {
    return false;
  }
  out->resize(dest_len);
  return true;
}

bool bzip2_decompress(const uint8_t* in, size_t n, std::vector<uint8_t>* out) {
  size_t cap = n * 4 + 1024;
  for (int attempt = 0; attempt < 16; attempt++) {
    out->assign(cap, 0);
    unsigned dest_len = static_cast<unsigned>(cap);
    int rc = BZ2_bzBuffToBuffDecompress(
        reinterpret_cast<char*>(out->data()), &dest_len,
        const_cast<char*>(reinterpret_cast<const char*>(in)),
        static_cast<unsigned>(n), 0, 0);
    if (rc == BZ_OK) {
      out->resize(dest_len);
      return true;
    }
    if (rc != BZ_OUTBUFF_FULL) {
      return false;
    }
    cap *= 2;
  }
  return false;
}

bool xz_compress(const uint8_t* in, size_t n, std::vector<uint8_t>* out) {
  size_t bound = lzma_stream_buffer_bound(n);
  out->assign(bound, 0);
  size_t out_pos = 0;
  lzma_ret ret = lzma_easy_buffer_encode(6, LZMA_CHECK_CRC64, nullptr, in, n,
                                         out->data(), &out_pos, bound);
  if (ret != LZMA_OK) {
    return false;
  }
  out->resize(out_pos);
  return true;
}

bool xz_decompress(const uint8_t* in, size_t n, std::vector<uint8_t>* out) {
  size_t cap = n * 4 + 1024;
  for (int attempt = 0; attempt < 16; attempt++) {
    out->assign(cap, 0);
    uint64_t memlimit = UINT64_MAX;
    size_t in_pos = 0;
    size_t out_pos = 0;
    lzma_ret ret =
        lzma_stream_buffer_decode(&memlimit, 0, nullptr, in, &in_pos, n,
                                  out->data(), &out_pos, cap);
    if (ret == LZMA_OK && in_pos == n) {
      out->resize(out_pos);
      return true;
    }
    if (ret != LZMA_BUF_ERROR) {
      return false;
    }
    cap *= 2;
  }
  return false;
}

bool zstd_compress(const uint8_t* in, size_t n, std::vector<uint8_t>* out) {
  size_t bound = ZSTD_compressBound(n);
  out->assign(bound, 0);
  size_t got = ZSTD_compress(out->data(), bound, in, n, 3);
  if (ZSTD_isError(got)) {
    return false;
  }
  out->resize(got);
  return true;
}

bool zstd_decompress(const uint8_t* in, size_t n, std::vector<uint8_t>* out) {
  unsigned long long size = ZSTD_getFrameContentSize(in, n);
  if (size == ZSTD_CONTENTSIZE_ERROR) {
    return false;
  }
  if (size == ZSTD_CONTENTSIZE_UNKNOWN) {
    size = n * 4 + 1024;
  }
  for (int attempt = 0; attempt < 16; attempt++) {
    out->assign(static_cast<size_t>(size), 0);
    size_t got = ZSTD_decompress(out->data(), out->size(), in, n);
    if (!ZSTD_isError(got)) {
      out->resize(got);
      return true;
    }
    size *= 2;
  }
  return false;
}

bool lz4_compress(const uint8_t* in, size_t n, std::vector<uint8_t>* out) {
  size_t bound = LZ4F_compressFrameBound(n, nullptr);
  out->assign(bound, 0);
  size_t got = LZ4F_compressFrame(out->data(), bound, in, n, nullptr);
  if (LZ4F_isError(got)) {
    return false;
  }
  out->resize(got);
  return true;
}

bool lz4_decompress(const uint8_t* in, size_t n, std::vector<uint8_t>* out) {
  LZ4F_dctx* ctx = nullptr;
  if (LZ4F_isError(LZ4F_createDecompressionContext(&ctx, LZ4F_VERSION))) {
    return false;
  }
  out->clear();
  size_t in_pos = 0;
  std::vector<uint8_t> buf(64 * 1024);
  bool ok = true;
  while (in_pos < n) {
    size_t src_size = n - in_pos;
    size_t dst_size = buf.size();
    size_t hint =
        LZ4F_decompress(ctx, buf.data(), &dst_size, in + in_pos, &src_size, nullptr);
    if (LZ4F_isError(hint)) {
      ok = false;
      break;
    }
    out->insert(out->end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(dst_size));
    in_pos += src_size;
    if (hint == 0) {
      break;
    }
    if (src_size == 0 && dst_size == 0) {
      ok = false;
      break;
    }
  }
  LZ4F_freeDecompressionContext(ctx);
  return ok && in_pos == n;
}

bool brotli_compress(const uint8_t* in, size_t n, std::vector<uint8_t>* out) {
  size_t bound = BrotliEncoderMaxCompressedSize(n);
  if (bound == 0) {
    bound = n + 1024;
  }
  out->assign(bound, 0);
  size_t encoded = bound;
  if (!BrotliEncoderCompress(5, BROTLI_DEFAULT_WINDOW, BROTLI_DEFAULT_MODE, n,
                             in, &encoded, out->data())) {
    return false;
  }
  out->resize(encoded);
  return true;
}

bool brotli_decompress(const uint8_t* in, size_t n, std::vector<uint8_t>* out) {
  BrotliDecoderState* state = BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
  if (state == nullptr) {
    return false;
  }
  out->clear();
  const uint8_t* next_in = in;
  size_t available_in = n;
  std::vector<uint8_t> buf(64 * 1024);
  bool ok = false;
  for (;;) {
    uint8_t* next_out = buf.data();
    size_t available_out = buf.size();
    BrotliDecoderResult rc = BrotliDecoderDecompressStream(
        state, &available_in, &next_in, &available_out, &next_out, nullptr);
    size_t produced = buf.size() - available_out;
    out->insert(out->end(), buf.begin(),
                buf.begin() + static_cast<std::ptrdiff_t>(produced));
    if (rc == BROTLI_DECODER_RESULT_SUCCESS) {
      ok = available_in == 0;
      break;
    }
    if (rc == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT) {
      continue;
    }
    if (rc == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT && produced > 0) {
      continue;
    }
    break;
  }
  BrotliDecoderDestroyInstance(state);
  return ok;
}

bool ends_with(std::string_view name, std::string_view suffix) {
  return name.size() >= suffix.size() &&
         name.substr(name.size() - suffix.size()) == suffix;
}

}  // namespace

Kind detect(const uint8_t* data, size_t n) {
  if (data == nullptr || n < 2) {
    return Kind::None;
  }
  if (n >= 2 && data[0] == 0x1f && data[1] == 0x8b) {
    return Kind::Gzip;
  }
  if (n >= 3 && data[0] == 'B' && data[1] == 'Z' && data[2] == 'h') {
    return Kind::Bzip2;
  }
  if (n >= 6 && data[0] == 0xfd && data[1] == '7' && data[2] == 'z' &&
      data[3] == 'X' && data[4] == 'Z' && data[5] == 0) {
    return Kind::Xz;
  }
  if (n >= 4 && data[0] == 0x28 && data[1] == 0xb5 && data[2] == 0x2f &&
      data[3] == 0xfd) {
    return Kind::Zstd;
  }
  if (n >= 4 && data[0] == 0x04 && data[1] == 0x22 && data[2] == 0x4d &&
      data[3] == 0x18) {
    return Kind::Lz4;
  }
  return Kind::None;
}

Kind from_suffix(std::string_view name) {
  if (ends_with(name, ".tar.gz") || ends_with(name, ".tgz") ||
      ends_with(name, ".gz")) {
    return Kind::Gzip;
  }
  if (ends_with(name, ".tar.bz2") || ends_with(name, ".tbz2") ||
      ends_with(name, ".tbz") || ends_with(name, ".bz2")) {
    return Kind::Bzip2;
  }
  if (ends_with(name, ".tar.xz") || ends_with(name, ".txz") ||
      ends_with(name, ".xz")) {
    return Kind::Xz;
  }
  if (ends_with(name, ".tar.zst") || ends_with(name, ".tzst") ||
      ends_with(name, ".zst")) {
    return Kind::Zstd;
  }
  if (ends_with(name, ".tar.lz4") || ends_with(name, ".lz4")) {
    return Kind::Lz4;
  }
  if (ends_with(name, ".tar.br") || ends_with(name, ".br")) {
    return Kind::Brotli;
  }
  return Kind::None;
}

const char* suffix(Kind kind) {
  switch (kind) {
    case Kind::Gzip:
      return ".gz";
    case Kind::Bzip2:
      return ".bz2";
    case Kind::Xz:
      return ".xz";
    case Kind::Zstd:
      return ".zst";
    case Kind::Lz4:
      return ".lz4";
    case Kind::Brotli:
      return ".br";
    case Kind::None:
      break;
  }
  return "";
}

const char* name(Kind kind) {
  switch (kind) {
    case Kind::Gzip:
      return "gzip";
    case Kind::Bzip2:
      return "bzip2";
    case Kind::Xz:
      return "xz";
    case Kind::Zstd:
      return "zstd";
    case Kind::Lz4:
      return "lz4";
    case Kind::Brotli:
      return "brotli";
    case Kind::None:
      break;
  }
  return "none";
}

bool compress(Kind kind, const uint8_t* in, size_t n, std::vector<uint8_t>* out) {
  if (out == nullptr || (n > 0 && in == nullptr)) {
    return false;
  }
  switch (kind) {
    case Kind::Gzip:
      return gzip_compress(in, n, out);
    case Kind::Bzip2:
      return bzip2_compress(in, n, out);
    case Kind::Xz:
      return xz_compress(in, n, out);
    case Kind::Zstd:
      return zstd_compress(in, n, out);
    case Kind::Lz4:
      return lz4_compress(in, n, out);
    case Kind::Brotli:
      return brotli_compress(in, n, out);
    case Kind::None:
      break;
  }
  return false;
}

bool decompress(Kind kind, const uint8_t* in, size_t n,
                std::vector<uint8_t>* out) {
  if (out == nullptr || in == nullptr || n == 0) {
    return false;
  }
  switch (kind) {
    case Kind::Gzip:
      return gzip_decompress(in, n, out);
    case Kind::Bzip2:
      return bzip2_decompress(in, n, out);
    case Kind::Xz:
      return xz_decompress(in, n, out);
    case Kind::Zstd:
      return zstd_decompress(in, n, out);
    case Kind::Lz4:
      return lz4_decompress(in, n, out);
    case Kind::Brotli:
      return brotli_decompress(in, n, out);
    case Kind::None:
      break;
  }
  return false;
}

}  // namespace codec
