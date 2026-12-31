#pragma once

#include <utility>

namespace bmv {

template <typename T>
class ComPtr {
public:
    ComPtr() noexcept = default;
    explicit ComPtr(T *ptr) noexcept : ptr_(ptr) {}

    ComPtr(const ComPtr &other) noexcept : ptr_(other.ptr_) {
        if (ptr_) {
            ptr_->AddRef();
        }
    }

    ComPtr(ComPtr &&other) noexcept : ptr_(std::exchange(other.ptr_, nullptr)) {}

    ComPtr &operator=(const ComPtr &other) noexcept {
        if (this != &other) {
            reset();
            ptr_ = other.ptr_;
            if (ptr_) {
                ptr_->AddRef();
            }
        }
        return *this;
    }

    ComPtr &operator=(ComPtr &&other) noexcept {
        if (this != &other) {
            reset();
            ptr_ = std::exchange(other.ptr_, nullptr);
        }
        return *this;
    }

    ~ComPtr() { reset(); }

    void reset() noexcept {
        if (ptr_) {
            ptr_->Release();
            ptr_ = nullptr;
        }
    }

    T *get() const noexcept { return ptr_; }
    T *operator->() const noexcept { return ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

    T **put() noexcept {
        reset();
        return &ptr_;
    }

    void **put_void() noexcept {
        reset();
        return reinterpret_cast<void **>(&ptr_);
    }

private:
    T *ptr_ = nullptr;
};

} /* namespace bmv */
