/*
 * /bin/diff — compare two files.
 *
 *   diff [-uq] FILE1 FILE2
 *
 * -u  unified diff (default context 3)
 * -q  report only whether files differ
 * Default output is the traditional "< / >" format.
 */
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr size_t kMaxLines = 20000;
constexpr size_t kMaxBytes = 2u * 1024u * 1024u;

void usage() {
  std::println(stderr, "usage: diff [-uq] FILE1 FILE2");
}

bool read_lines(const char* path, std::vector<std::string>* out) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    std::perror(path);
    return false;
  }
  std::string carry;
  char chunk[4096];
  size_t total = 0;
  for (;;) {
    ssize_t n = read(fd, chunk, sizeof(chunk));
    if (n < 0) {
      std::perror(path);
      close(fd);
      return false;
    }
    if (n == 0) {
      break;
    }
    total += static_cast<size_t>(n);
    if (total > kMaxBytes) {
      std::fprintf(stderr, "diff: %s: file too large\n", path);
      close(fd);
      return false;
    }
    for (ssize_t i = 0; i < n; i++) {
      if (chunk[i] == '\n') {
        out->push_back(carry);
        carry.clear();
        if (out->size() > kMaxLines) {
          std::fprintf(stderr, "diff: %s: too many lines\n", path);
          close(fd);
          return false;
        }
      } else {
        carry.push_back(chunk[i]);
      }
    }
  }
  close(fd);
  if (!carry.empty()) {
    out->push_back(carry);
  }
  return true;
}

void emit_normal(const std::vector<std::string>& a,
                 const std::vector<std::string>& b,
                 const std::vector<std::vector<int>>& dp) {
  size_t i = a.size();
  size_t j = b.size();
  struct Hunk {
    size_t a0, a1, b0, b1;
  };
  std::vector<Hunk> hunks;
  while (i > 0 || j > 0) {
    if (i > 0 && j > 0 && a[i - 1] == b[j - 1]) {
      i--;
      j--;
      continue;
    }
    Hunk h{i, i, j, j};
    while (i > 0 || j > 0) {
      if (i > 0 && j > 0 && a[i - 1] == b[j - 1]) {
        break;
      }
      if (j > 0 && (i == 0 || dp[i][j - 1] >= dp[i - 1][j])) {
        j--;
        h.b0 = j;
      } else if (i > 0) {
        i--;
        h.a0 = i;
      }
    }
    hunks.push_back(h);
  }
  std::reverse(hunks.begin(), hunks.end());
  for (const Hunk& h : hunks) {
    size_t alen = h.a1 - h.a0;
    size_t blen = h.b1 - h.b0;
    if (alen == 0 && blen == 0) {
      continue;
    }
    if (alen == 0) {
      std::printf("%zua%zu,%zu\n", h.a0, h.b0 + 1, h.b1);
    } else if (blen == 0) {
      std::printf("%zu,%zud%zu\n", h.a0 + 1, h.a1, h.b0);
    } else {
      std::printf("%zu,%zuc%zu,%zu\n", h.a0 + 1, h.a1, h.b0 + 1, h.b1);
    }
    for (size_t k = h.a0; k < h.a1; k++) {
      std::printf("< %s\n", a[k].c_str());
    }
    if (alen > 0 && blen > 0) {
      std::printf("---\n");
    }
    for (size_t k = h.b0; k < h.b1; k++) {
      std::printf("> %s\n", b[k].c_str());
    }
  }
}

void emit_unified(const char* path_a, const char* path_b,
                  const std::vector<std::string>& a,
                  const std::vector<std::string>& b,
                  const std::vector<std::vector<int>>& dp, int ctx) {
  std::printf("--- %s\n", path_a);
  std::printf("+++ %s\n", path_b);

  size_t i = a.size();
  size_t j = b.size();
  struct Edit {
    enum { Keep, Del, Add } kind;
    size_t ai, bi;
  };
  std::vector<Edit> edits;
  while (i > 0 || j > 0) {
    if (i > 0 && j > 0 && a[i - 1] == b[j - 1]) {
      edits.push_back({Edit::Keep, i - 1, j - 1});
      i--;
      j--;
    } else if (j > 0 && (i == 0 || dp[i][j - 1] >= dp[i - 1][j])) {
      edits.push_back({Edit::Add, i, j - 1});
      j--;
    } else {
      edits.push_back({Edit::Del, i - 1, j});
      i--;
    }
  }
  std::reverse(edits.begin(), edits.end());

  /* Mark change positions, then expand context windows into hunks. */
  std::vector<char> change(edits.size(), 0);
  for (size_t k = 0; k < edits.size(); k++) {
    if (edits[k].kind != Edit::Keep) {
      change[k] = 1;
    }
  }
  size_t k = 0;
  while (k < edits.size()) {
    while (k < edits.size() && !change[k]) {
      k++;
    }
    if (k >= edits.size()) {
      break;
    }
    size_t start = k > static_cast<size_t>(ctx) ? k - static_cast<size_t>(ctx) : 0;
    size_t end = k;
    while (end < edits.size()) {
      if (change[end]) {
        end++;
        continue;
      }
      size_t run = 0;
      while (end + run < edits.size() && !change[end + run]) {
        run++;
      }
      if (run > static_cast<size_t>(ctx) * 2 &&
          end + run < edits.size()) {
        end += static_cast<size_t>(ctx);
        break;
      }
      end += run;
    }
    if (end > edits.size()) {
      end = edits.size();
    }
    /* Extend trailing context. */
    size_t trail = 0;
    while (end < edits.size() && trail < static_cast<size_t>(ctx) &&
           !change[end]) {
      end++;
      trail++;
    }

    size_t a_start = 0;
    size_t b_start = 0;
    size_t a_count = 0;
    size_t b_count = 0;
    bool have_a = false;
    bool have_b = false;
    for (size_t t = start; t < end; t++) {
      if (edits[t].kind == Edit::Keep || edits[t].kind == Edit::Del) {
        if (!have_a) {
          a_start = edits[t].ai + 1;
          have_a = true;
        }
        a_count++;
      }
      if (edits[t].kind == Edit::Keep || edits[t].kind == Edit::Add) {
        if (!have_b) {
          b_start = edits[t].bi + 1;
          have_b = true;
        }
        b_count++;
      }
    }
    if (!have_a) {
      a_start = start < edits.size() && edits[start].kind == Edit::Add
                    ? edits[start].ai
                    : 0;
      if (a_start > 0) {
        /* insertion after line a_start */
      }
      a_start = a_start == 0 ? 0 : a_start; /* unix uses 0 for empty */
    }
    if (!have_b) {
      b_start = 0;
    }
    std::printf("@@ -%zu,%zu +%zu,%zu @@\n", a_start, a_count, b_start,
                b_count);
    for (size_t t = start; t < end; t++) {
      if (edits[t].kind == Edit::Keep) {
        std::printf(" %s\n", a[edits[t].ai].c_str());
      } else if (edits[t].kind == Edit::Del) {
        std::printf("-%s\n", a[edits[t].ai].c_str());
      } else {
        std::printf("+%s\n", b[edits[t].bi].c_str());
      }
    }
    k = end;
  }
}

}  // namespace

int main(int argc, char** argv) {
  bool unified = false;
  bool brief = false;
  std::vector<char*> files;

  for (int i = 1; i < argc; i++) {
    std::string_view a = argv[i];
    if (a == "-u" || a == "--unified") {
      unified = true;
      continue;
    }
    if (a == "-q" || a == "--brief") {
      brief = true;
      continue;
    }
    if (a == "-h" || a == "--help") {
      usage();
      return 0;
    }
    if (a.size() >= 2 && a[0] == '-' && a[1] != '-') {
      for (size_t k = 1; k < a.size(); k++) {
        if (a[k] == 'u') {
          unified = true;
        } else if (a[k] == 'q') {
          brief = true;
        } else {
          usage();
          return 2;
        }
      }
      continue;
    }
    files.push_back(argv[i]);
  }
  if (files.size() != 2) {
    usage();
    return 2;
  }

  std::vector<std::string> a;
  std::vector<std::string> b;
  if (!read_lines(files[0], &a) || !read_lines(files[1], &b)) {
    return 2;
  }

  if (a == b) {
    return 0;
  }
  if (brief) {
    std::println("Files {} and {} differ", files[0], files[1]);
    return 1;
  }

  const size_t n = a.size();
  const size_t m = b.size();
  std::vector<std::vector<int>> dp(n + 1, std::vector<int>(m + 1, 0));
  for (size_t i = 1; i <= n; i++) {
    for (size_t j = 1; j <= m; j++) {
      if (a[i - 1] == b[j - 1]) {
        dp[i][j] = dp[i - 1][j - 1] + 1;
      } else {
        dp[i][j] = std::max(dp[i - 1][j], dp[i][j - 1]);
      }
    }
  }

  if (unified) {
    emit_unified(files[0], files[1], a, b, dp, 3);
  } else {
    emit_normal(a, b, dp);
  }
  return 1;
}
