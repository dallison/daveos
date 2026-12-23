// SPDX-License-Identifier: Apache-2.0

#include "login_ui.h"

#include "draw.h"
#include "font_ui.h"

#include <crypt.h>
#include <pwd.h>
#include <shadow.h>

#include <algorithm>
#include <cstring>

namespace davewm {
namespace {

constexpr uint32_t kPanelBg = 0x00202838;
constexpr uint32_t kFieldBg = 0x00101828;
constexpr uint32_t kFieldFocus = 0x00304868;
constexpr uint32_t kWhite = 0x00ffffff;
constexpr uint32_t kGrey = 0x00e0e0e0;
constexpr uint32_t kHint = 0x00a0a8b0;
constexpr uint32_t kError = 0x00ff6060;
constexpr int kPanelW = 480;
constexpr int kPanelH = 280;
constexpr int kFieldH = 36;
constexpr int kFieldPadX = 24;
constexpr int kMaxUser = 32;
constexpr int kMaxPass = 64;

}  // namespace

bool password_ok(std::string_view user, std::string_view pass) {
  if (user.empty()) {
    return false;
  }
  std::string name(user);
  struct spwd* sp = getspnam(name.c_str());
  if (sp == nullptr) {
    return false;
  }
  const char* hash = sp->sp_pwdp != nullptr ? sp->sp_pwdp : "";
  if (hash[0] == '\0') {
    return true;
  }
  if (hash[0] == '*' || hash[0] == '!') {
    return false;
  }
  std::string pass_str(pass);
  char* got = crypt(pass_str.c_str(), hash);
  return got != nullptr && std::strcmp(got, hash) == 0;
}

void LoginUi::layout(int sw, int sh, int* panel_x, int* panel_y, int* panel_w,
                     int* panel_h, int* user_y, int* pass_y) const {
  *panel_w = kPanelW;
  *panel_h = kPanelH;
  *panel_x = (sw - kPanelW) / 2;
  *panel_y = (sh - kPanelH) / 2;
  *user_y = *panel_y + 88;
  *pass_y = *panel_y + 148;
}

void paint_caret(std::span<uint8_t> pix, uint32_t stride, int field_x,
                 int field_y, int field_w, int nchars, int sw, int sh) {
  const int text_x = field_x + 8;
  const int text_y = field_y + (kFieldH - kUiFontH) / 2;
  int cx = text_x + nchars * kUiFontW;
  const int limit = field_x + field_w - 6;
  if (cx > limit) {
    cx = limit;
  }
  fill_rect(pix, stride, cx, text_y, 2, kUiFontH, kWhite, sw, sh);
}

void LoginUi::caret_rect(int sw, int sh, int* x, int* y, int* w, int* h) const {
  int px = 0, py = 0, pw = 0, ph = 0, user_y = 0, pass_y = 0;
  layout(sw, sh, &px, &py, &pw, &ph, &user_y, &pass_y);
  const int field_w = pw - 2 * kFieldPadX;
  const int field_x = px + kFieldPadX;
  const int field_y = focus_ == LoginField::User ? user_y : pass_y;
  const int nchars = focus_ == LoginField::User
                         ? static_cast<int>(user_.size())
                         : static_cast<int>(password_.size());
  const int text_x = field_x + 8;
  const int text_y = field_y + (kFieldH - kUiFontH) / 2;
  int cx = text_x + nchars * kUiFontW;
  const int limit = field_x + field_w - 6;
  if (cx > limit) {
    cx = limit;
  }
  *x = cx;
  *y = text_y;
  *w = 2;
  *h = kUiFontH;
}

void LoginUi::paint(std::span<uint8_t> pix, uint32_t stride, int sw, int sh,
                    bool caret_on) const {
  int px = 0, py = 0, pw = 0, ph = 0, user_y = 0, pass_y = 0;
  layout(sw, sh, &px, &py, &pw, &ph, &user_y, &pass_y);
  const int field_w = pw - 2 * kFieldPadX;
  const int field_x = px + kFieldPadX;

  fill_rect(pix, stride, px, py, pw, ph, kPanelBg, sw, sh);
  draw_text_scaled(pix, stride, px + kFieldPadX, py + 24, "DaveOS Login", kWhite,
                   2);
  draw_text_scaled(pix, stride, px + kFieldPadX, py + 60, "Username", kHint, 2);

  const uint32_t user_bg =
      focus_ == LoginField::User ? kFieldFocus : kFieldBg;
  fill_rect(pix, stride, field_x, user_y, field_w, kFieldH, user_bg, sw, sh);
  draw_text_scaled(pix, stride, field_x + 8, user_y + 8, user_, kWhite, 2);
  if (caret_on && focus_ == LoginField::User) {
    paint_caret(pix, stride, field_x, user_y, field_w,
                static_cast<int>(user_.size()), sw, sh);
  }

  draw_text_scaled(pix, stride, px + kFieldPadX, pass_y - 28, "Password", kHint,
                   2);
  const uint32_t pass_bg =
      focus_ == LoginField::Password ? kFieldFocus : kFieldBg;
  fill_rect(pix, stride, field_x, pass_y, field_w, kFieldH, pass_bg, sw, sh);
  std::string stars(password_.size(), '*');
  draw_text_scaled(pix, stride, field_x + 8, pass_y + 8, stars, kWhite, 2);
  if (caret_on && focus_ == LoginField::Password) {
    paint_caret(pix, stride, field_x, pass_y, field_w,
                static_cast<int>(stars.size()), sw, sh);
  }

  if (!error_.empty()) {
    draw_text_scaled(pix, stride, px + kFieldPadX, py + ph - 48, error_, kError,
                     2);
  } else {
    draw_text_scaled(pix, stride, px + kFieldPadX, py + ph - 48,
                     "Enter to sign in", kGrey, 2);
  }
}

bool LoginUi::over_text_field(int x, int y, int sw, int sh) const {
  int px = 0, py = 0, pw = 0, ph = 0, user_y = 0, pass_y = 0;
  layout(sw, sh, &px, &py, &pw, &ph, &user_y, &pass_y);
  const int fx0 = px + kFieldPadX;
  const int fx1 = px + pw - kFieldPadX;
  if (x >= fx0 && x < fx1 && y >= user_y && y < user_y + kFieldH) {
    return true;
  }
  return x >= fx0 && x < fx1 && y >= pass_y && y < pass_y + kFieldH;
}

bool LoginUi::on_click(int x, int y, int sw, int sh) {
  int px = 0, py = 0, pw = 0, ph = 0, user_y = 0, pass_y = 0;
  layout(sw, sh, &px, &py, &pw, &ph, &user_y, &pass_y);
  const int fx0 = px + kFieldPadX;
  const int fx1 = px + pw - kFieldPadX;
  if (x >= fx0 && x < fx1 && y >= user_y && y < user_y + kFieldH) {
    focus_ = LoginField::User;
    return true;
  }
  if (x >= fx0 && x < fx1 && y >= pass_y && y < pass_y + kFieldH) {
    focus_ = LoginField::Password;
    return true;
  }
  return false;
}

bool LoginUi::submit(bool* authenticated, std::string* user_out) {
  error_.clear();
  if (user_.empty()) {
    error_ = "Enter a username";
    focus_ = LoginField::User;
    return true;
  }
  if (getpwnam(user_.c_str()) == nullptr) {
    error_ = "Login incorrect";
    password_.clear();
    focus_ = LoginField::Password;
    return true;
  }
  if (!password_ok(user_, password_)) {
    error_ = "Login incorrect";
    password_.clear();
    focus_ = LoginField::Password;
    return true;
  }
  *authenticated = true;
  *user_out = user_;
  return true;
}

bool LoginUi::try_root_empty(bool* authenticated, std::string* user_out) {
  user_ = "root";
  password_.clear();
  focus_ = LoginField::Password;
  return submit(authenticated, user_out);
}

bool LoginUi::on_key(char c, bool* authenticated, std::string* user_out) {
  *authenticated = false;
  if (c == '\t') {
    focus_ = (focus_ == LoginField::User) ? LoginField::Password
                                          : LoginField::User;
    return true;
  }
  if (c == 0x1b) {
    if (!password_.empty()) {
      password_.clear();
      error_.clear();
      return true;
    }
    return false;
  }
  if (c == '\n' || c == '\r') {
    if (focus_ == LoginField::User) {
      focus_ = LoginField::Password;
      return true;
    }
    return submit(authenticated, user_out);
  }
  if (c == 0x7f || c == 0x08) {
    std::string& field =
        (focus_ == LoginField::User) ? user_ : password_;
    if (!field.empty()) {
      field.pop_back();
      error_.clear();
      return true;
    }
    return false;
  }
  if (static_cast<unsigned char>(c) < 0x20 ||
      static_cast<unsigned char>(c) >= 0x7f) {
    return false;
  }
  std::string& field = (focus_ == LoginField::User) ? user_ : password_;
  const size_t cap =
      (focus_ == LoginField::User) ? kMaxUser : static_cast<size_t>(kMaxPass);
  if (field.size() >= cap) {
    return false;
  }
  field.push_back(c);
  error_.clear();
  return true;
}

}  // namespace davewm
