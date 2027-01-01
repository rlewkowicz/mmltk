module;
// Validation-only input capabilities for Ubuntu Weston 13.0.0-4build3.
// Weston includes Wayland's math.h inside extern "C"; establish its C++ linkage first.
#include <cmath>
#include <libweston/libweston.h>
/// Supply pointer and keyboard capabilities on the private validation compositor.
export module mmltk.tools.headless_weston_seat;
import std;
// These exported functions are private in Weston 13. The builder and runtime
// packages must retain the identical version pinned in the validation image.
// Declarations: wayland/weston tag 13.0.0, libweston/libweston-internal.h.
// Ownership: libweston/input.c; upstream fake-seat change:
// 0126a5b4fc03c3ac7f023d87303bf09f7d494ac1.
extern "C" {
/// Attach the named seat to its compositor before initializing either device.
void weston_seat_init(weston_seat*, weston_compositor*, const char*);
/// Initialize the seat pointer. A negative result aborts installation.
int weston_seat_init_pointer(weston_seat*);
/// Initialize the keyboard with the supplied keymap or the compositor default.
int weston_seat_init_keyboard(weston_seat*, xkb_keymap*);
/// Release all initialized devices, including after partial installation.
void weston_seat_release(weston_seat*);
}

namespace {
/// Keep the default seat alive until its compositor is destroyed.
class HeadlessSeat final {
public:
  /// Register a seat and prepare a detached destruction listener.
  explicit HeadlessSeat(weston_compositor* compositor) noexcept {
    destroy_.owner = this;
    destroy_.notify = Destroy;
    wl_list_init(&destroy_.link);
    weston_seat_init(&seat_, compositor, "default");
  }

  /// Unlink the listener before returning the seat to Weston.
  ~HeadlessSeat() {
    wl_list_remove(&destroy_.link);
    weston_seat_release(&seat_);
  }

  /// The listener retains this instance's address for its entire lifetime.
  HeadlessSeat(const HeadlessSeat&) = delete;
  /// A live seat cannot take over another compositor registration.
  HeadlessSeat& operator=(const HeadlessSeat&) = delete;

  /// Subscribe to teardown only after both devices succeed. The caller must destroy on failure.
  bool Install(weston_compositor* compositor) noexcept {
    if (weston_seat_init_pointer(&seat_) < 0 || weston_seat_init_keyboard(&seat_, nullptr) < 0) {
      return false;
    }
    wl_signal_add(&compositor->destroy_signal, &destroy_);
    return true;
  }

private:
  /// Associate Weston's destruction callback with the C++ lifetime owner.
  struct DestroyListener : wl_listener {
    /// Back-pointer valid until the listener unlinks during destruction.
    HeadlessSeat* owner = nullptr;
  };

  /// Retire the installed seat when Weston sends its destruction signal.
  static void Destroy(wl_listener* listener, void*) noexcept {
    delete static_cast<DestroyListener*>(listener)->owner;
  }

  /// Stable storage registered under the default seat name.
  weston_seat seat_{};
  /// Embedded callback registration, detached until device initialization completes.
  DestroyListener destroy_{};
};
}  // namespace

/// Install the validation seat before compositor readiness. Return zero on success or
/// minus one after unwinding allocation or device setup failure.
export int mmltk_headless_weston_seat(weston_compositor* compositor, int*, char*[]) {
  auto seat = std::unique_ptr<HeadlessSeat>(new (std::nothrow) HeadlessSeat(compositor));
  if (!seat || !seat->Install(compositor)) {
    return -1;
  }
  // The compositor's destroy listener now owns the seat and both devices.
  seat.release();
  return 0;
}
