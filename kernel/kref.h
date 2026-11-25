#ifndef DAVEOS_KREF_H_
#define DAVEOS_KREF_H_

#include <concepts>
#include <utility>

/*
 * Intrusive reference-counted owning pointer for kernel objects that already
 * manage a refcount (Vnode, File, …). Prefer this over shared_ptr: no separate
 * control block, deterministic put() on the object itself.
 */

template <class T>
concept IntrusiveRefCounted = requires(T* p) {
  { p->ref() } -> std::same_as<void>;
  { p->put() } -> std::same_as<void>;
};

template <IntrusiveRefCounted T>
class KRefPtr {
 public:
  constexpr KRefPtr() noexcept = default;

  /* Take an existing +1 reference (e.g. from T::create / open). */
  static constexpr KRefPtr adopt(T* p) noexcept { return KRefPtr(p, adopt_t{}); }

  /* Share an already-live object (bumps ref). */
  static KRefPtr share(T* p) {
    if (p != nullptr) {
      p->ref();
    }
    return KRefPtr(p, adopt_t{});
  }

  KRefPtr(const KRefPtr& other) : ptr_(other.ptr_) {
    if (ptr_ != nullptr) {
      ptr_->ref();
    }
  }

  KRefPtr(KRefPtr&& other) noexcept : ptr_(other.ptr_) { other.ptr_ = nullptr; }

  ~KRefPtr() { reset(); }

  KRefPtr& operator=(const KRefPtr& other) {
    if (this != &other) {
      KRefPtr tmp(other);
      swap(tmp);
    }
    return *this;
  }

  KRefPtr& operator=(KRefPtr&& other) noexcept {
    if (this != &other) {
      reset();
      ptr_ = other.ptr_;
      other.ptr_ = nullptr;
    }
    return *this;
  }

  void reset() noexcept {
    if (ptr_ != nullptr) {
      T* p = ptr_;
      ptr_ = nullptr;
      p->put();
    }
  }

  T* get() const noexcept { return ptr_; }
  T* release() noexcept {
    T* p = ptr_;
    ptr_ = nullptr;
    return p;
  }

  explicit operator bool() const noexcept { return ptr_ != nullptr; }
  T* operator->() const noexcept { return ptr_; }
  T& operator*() const noexcept { return *ptr_; }

  void swap(KRefPtr& other) noexcept {
    T* tmp = ptr_;
    ptr_ = other.ptr_;
    other.ptr_ = tmp;
  }

  friend bool operator==(const KRefPtr& a, const KRefPtr& b) noexcept {
    return a.ptr_ == b.ptr_;
  }
  friend bool operator==(const KRefPtr& a, decltype(nullptr)) noexcept {
    return a.ptr_ == nullptr;
  }

 private:
  struct adopt_t {};
  constexpr explicit KRefPtr(T* p, adopt_t) noexcept : ptr_(p) {}

  T* ptr_ = nullptr;
};

#endif /* DAVEOS_KREF_H_ */
