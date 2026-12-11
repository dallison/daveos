#pragma once

/* Freestanding absl::FunctionRef for DaveOS Phaser builds. */

#include <memory>
#include <type_traits>
#include <utility>

namespace absl {

template <typename Signature>
class FunctionRef;

template <typename R, typename... Args>
class FunctionRef<R(Args...)> {
 public:
  template <typename F,
            typename = std::enable_if_t<
                !std::is_same_v<std::decay_t<F>, FunctionRef> &&
                std::is_invocable_r_v<R, F&, Args...>>>
  FunctionRef(F&& f) noexcept
      : obj_(const_cast<void*>(static_cast<const void*>(std::addressof(f)))),
        invoker_(&InvokeObj<std::remove_reference_t<F>>) {}

  FunctionRef(const FunctionRef&) noexcept = default;
  FunctionRef& operator=(const FunctionRef&) noexcept = default;

  R operator()(Args... args) const {
    return invoker_(obj_, std::forward<Args>(args)...);
  }

 private:
  template <typename F>
  static R InvokeObj(void* obj, Args... args) {
    return (*static_cast<F*>(obj))(std::forward<Args>(args)...);
  }

  void* obj_ = nullptr;
  R (*invoker_)(void*, Args...) = nullptr;
};

}  // namespace absl
