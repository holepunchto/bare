#include <assert.h>
#include <js.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <utf.h>
#include <uv.h>

#include "../include/bare.h"

#include "addon.h"
#include "bare.js.h"
#include "context.h"
#include "runtime.h"
#include "thread.h"
#include "types.h"

#define bare_runtime__invoke_callback(runtime, callback, ...) \
  if (runtime->process->callbacks.callback) { \
    runtime->process->callbacks.callback( \
      (bare_t *) runtime->process, \
      ##__VA_ARGS__, \
      runtime->process->callbacks.callback##_data \
    ); \
  }

#define bare_runtime__invoke_callback_if_main_thread(runtime, callback, ...) \
  if (bare_runtime__is_main_thread(runtime)) { \
    bare_runtime__invoke_callback(runtime, callback, ##__VA_ARGS__); \
  }

static const js_type_tag_t bare_runtime__thread_tag = {
  .lower = 0x9d37d8154e8a4495,
  .upper = 0x35018251aa364fdd,
};

static const js_type_tag_t bare_runtime__addon_tag = {
  .lower = 0xb4e6c07f2a1d4830,
  .upper = 0x6f9c53e8d7b24a11,
};

typedef utf8_t bare_runtime__string_buffer_t[256];

static void
bare_runtime__free_string(utf8_t *string, utf8_t *buffer) {
  if (string != buffer) free(string);
}

// Reads the string into `buffer` when it fits and into a heap allocation when it
// doesn't, so that the stack only has to fit the common case. Release the result
// with `bare_runtime__free_string()`.
static utf8_t *
bare_runtime__get_string(js_env_t *env, js_value_t *value, bare_runtime__string_buffer_t buffer) {
  int err;

  bool is_string;
  err = js_is_string(env, value, &is_string);
  assert(err == 0);

  if (!is_string) {
    err = js_throw_type_error(env, NULL, "Value must be a string");
    assert(err == 0);

    return NULL;
  }

  size_t str_len;
  err = js_get_value_string_utf8(env, value, NULL, 0, &str_len);
  assert(err == 0);

  utf8_t *result = buffer;

  size_t len = sizeof(bare_runtime__string_buffer_t);

  if (str_len + 1 /* NULL */ > len) {
    len = str_len + 1 /* NULL */;

    result = malloc(len);
  }

  err = js_get_value_string_utf8(env, value, result, len, NULL);
  assert(err == 0);

  if (strlen((char *) result) != str_len) {
    bare_runtime__free_string(result, buffer);

    err = js_throw_type_error(env, NULL, "Value must not contain null bytes");
    assert(err == 0);

    return NULL;
  }

  return result;
}

static bool
bare_runtime__check_type(js_env_t *env, js_value_t *value, const js_type_tag_t *tag, const char *name) {
  int err;

  bool is_object;
  err = js_is_object(env, value, &is_object);
  assert(err == 0);

  bool tagged = false;

  if (is_object) {
    err = js_check_type_tag(env, value, tag, &tagged);
    assert(err == 0);
  }

  if (!tagged) {
    err = js_throw_type_errorf(env, NULL, "Receiver must be %s", name);
    assert(err == 0);
  }

  return tagged;
}

static inline bool
bare_runtime__is_main_thread(bare_runtime_t *runtime) {
  return runtime == &runtime->process->runtime;
}

static void
bare_runtime__abort_with_exception(js_env_t *env, js_value_t *error, const char *label) {
  int err;

  const char *description = "<unavailable>";

  bare_runtime__string_buffer_t buffer;

  js_value_t *string;
  err = js_coerce_to_string(env, error, &string);

  size_t len;
  if (err == 0) err = js_get_value_string_utf8(env, string, NULL, 0, &len);

  if (err == 0) {
    // The process is about to abort, so a heap allocation is never released.
    utf8_t *result = len + 1 /* NULL */ > sizeof(buffer) ? malloc(len + 1 /* NULL */) : buffer;

    if (result) err = js_get_value_string_utf8(env, string, result, len + 1 /* NULL */, NULL);

    if (result && err == 0) description = (char *) result;
  }

  fprintf(stderr, "%s %s\n", label, description);
  fflush(stderr);

#ifdef _WIN32
  // The debug runtime reports abort() in a dialog that blocks until someone
  // dismisses it, so the process is ended on the spot instead.
  __fastfail(FAST_FAIL_FATAL_APP_EXIT);
#else
  abort();
#endif
}

// Reading anything from an object can run code of the realm that made it, and
// that code is handed arguments made in the realm doing the reading. An object
// from another realm, which may be untrusted, therefore never reaches the
// handlers of this one, not even to describe it.
static bool
bare_runtime__is_foreign(js_env_t *env, bare_runtime_t *runtime, js_value_t *value) {
  int err;

  bool is_object;
  err = js_is_object(env, value, &is_object);
  assert(err == 0);

  if (!is_object) return false;

  js_value_t *exports;
  err = js_get_reference_value(env, runtime->exports, &exports);
  assert(err == 0);

  js_value_t *expected;
  err = js_get_object_global(env, exports, &expected);
  assert(err == 0);

  js_value_t *global;
  err = js_get_object_global(env, value, &global);
  assert(err == 0);

  bool equals;
  err = js_strict_equals(env, global, expected, &equals);
  assert(err == 0);

  return !equals;
}

static js_value_t *
bare_runtime__confine(js_env_t *env, bare_runtime_t *runtime, js_value_t *value, const char *message) {
  int err;

  if (!bare_runtime__is_foreign(env, runtime, value)) return value;

  js_value_t *description;
  err = js_create_string_utf8(env, (const utf8_t *) message, (size_t) -1, &description);
  assert(err == 0);

  js_value_t *result;
  err = js_create_error(env, NULL, description, &result);
  assert(err == 0);

  return result;
}

static void
bare_runtime__on_uncaught_exception(js_env_t *env, js_value_t *error, void *data) {
  int err;

  bare_runtime_t *runtime = data;

  // The exception may still be pending if it was raised while unwinding a
  // nested call into JavaScript, in which case the calls below would all fail.
  bool pending;
  err = js_is_exception_pending(env, &pending);
  assert(err == 0);

  if (pending) {
    js_value_t *ignore;
    err = js_get_and_clear_last_exception(env, &ignore);
    assert(err == 0);
  }

  js_handle_scope_t *scope;
  err = js_open_handle_scope(env, &scope);
  assert(err == 0);

  error = bare_runtime__confine(env, runtime, error, "Uncaught exception in another realm");

  js_value_t *exports;
  err = js_get_reference_value(env, runtime->exports, &exports);
  assert(err == 0);

  js_value_t *fn;
  err = js_get_named_property(env, exports, "onuncaughtexception", &fn);
  assert(err == 0);

  bool is_function;
  err = js_is_function(env, fn, &is_function);
  assert(err == 0);

  if (!is_function) bare_runtime__abort_with_exception(env, error, "Uncaught");

  js_value_t *global;
  err = js_get_global(env, &global);
  assert(err == 0);

  js_value_t *args[1] = {error};

  err = js_call_function(env, global, fn, 1, args, NULL);
  (void) err;

  err = js_close_handle_scope(env, scope);
  assert(err == 0);
}

// JavaScript run outside of the loop, such as from a callback of the toolkit
// an embedder integrates with, may start timers that the embedder does not know
// to wait for. Waking the loop has the embedder run it and so ask for its
// timeout again. The signal does nothing when no transition is pending.
static void
bare_runtime__on_stack_emptied(js_env_t *env, void *data) {
  int err;

  bare_runtime_t *runtime = data;

  if (runtime->running) return;

  err = uv_async_send(&runtime->signal);
  assert(err == 0);
}

static void
bare_runtime__on_unhandled_rejection(js_env_t *env, js_value_t *reason, js_value_t *promise, void *data) {
  int err;

  bare_runtime_t *runtime = data;

  js_handle_scope_t *scope;
  err = js_open_handle_scope(env, &scope);
  assert(err == 0);

  reason = bare_runtime__confine(env, runtime, reason, "Unhandled rejection in another realm");

  if (bare_runtime__is_foreign(env, runtime, promise)) {
    err = js_get_undefined(env, &promise);
    assert(err == 0);
  }

  js_value_t *exports;
  err = js_get_reference_value(env, runtime->exports, &exports);
  assert(err == 0);

  js_value_t *fn;
  err = js_get_named_property(env, exports, "onunhandledrejection", &fn);
  assert(err == 0);

  bool is_function;
  err = js_is_function(env, fn, &is_function);
  assert(err == 0);

  if (!is_function) bare_runtime__abort_with_exception(env, reason, "Uncaught (in promise)");

  js_value_t *global;
  err = js_get_global(env, &global);
  assert(err == 0);

  js_value_t *args[2] = {reason, promise};

  err = js_call_function(env, global, fn, 2, args, NULL);
  (void) err;

  err = js_close_handle_scope(env, scope);
  assert(err == 0);
}

static inline void
bare_runtime__on_before_exit(bare_runtime_t *runtime) {
  int err;

  js_env_t *env = runtime->env;

  js_handle_scope_t *scope;
  err = js_open_handle_scope(env, &scope);
  assert(err == 0);

  js_value_t *exports;
  err = js_get_reference_value(env, runtime->exports, &exports);
  assert(err == 0);

  js_value_t *fn;
  err = js_get_named_property(env, exports, "onbeforeexit", &fn);
  assert(err == 0);

  js_value_t *global;
  err = js_get_global(env, &global);
  assert(err == 0);

  err = js_call_function(env, global, fn, 0, NULL, NULL);
  (void) err;

  err = js_close_handle_scope(env, scope);
  assert(err == 0);

  bare_runtime__invoke_callback_if_main_thread(runtime, before_exit);
}

static inline void
bare_runtime__on_exit(bare_runtime_t *runtime) {
  int err;

  runtime->state = bare_runtime_state_exiting;

  err = uv_timer_stop(&runtime->timeout);
  assert(err == 0);

  js_env_t *env = runtime->env;

  js_handle_scope_t *scope;
  err = js_open_handle_scope(env, &scope);
  assert(err == 0);

  js_value_t *exports;
  err = js_get_reference_value(env, runtime->exports, &exports);
  assert(err == 0);

  js_value_t *fn;
  err = js_get_named_property(env, exports, "onexit", &fn);
  assert(err == 0);

  js_value_t *global;
  err = js_get_global(env, &global);
  assert(err == 0);

  err = js_call_function(env, global, fn, 0, NULL, NULL);
  (void) err;

  err = js_close_handle_scope(env, scope);
  assert(err == 0);

  bare_runtime__invoke_callback_if_main_thread(runtime, exit);
}

static inline void
bare_runtime__on_teardown(bare_runtime_t *runtime, int *exit_code) {
  int err;

  js_env_t *env = runtime->env;

  if (exit_code) *exit_code = 0;

  js_handle_scope_t *scope;
  err = js_open_handle_scope(env, &scope);
  assert(err == 0);

  js_value_t *exports;
  err = js_get_reference_value(env, runtime->exports, &exports);
  assert(err == 0);

  if (exit_code) {
    js_value_t *val;
    err = js_get_named_property(env, exports, "exitCode", &val);
    assert(err == 0);

    err = js_get_value_int32(env, val, exit_code);
    assert(err == 0);
  }

  err = js_close_handle_scope(env, scope);
  assert(err == 0);
}

static inline void
bare_runtime__on_suspend(bare_runtime_t *runtime, int linger) {
  int err;

  if (runtime->state != bare_runtime_state_active) return;

  runtime->state = bare_runtime_state_suspending;

  js_env_t *env = runtime->env;

  js_handle_scope_t *scope;
  err = js_open_handle_scope(env, &scope);
  assert(err == 0);

  js_value_t *exports;
  err = js_get_reference_value(env, runtime->exports, &exports);
  assert(err == 0);

  js_value_t *fn;
  err = js_get_named_property(env, exports, "onsuspend", &fn);
  assert(err == 0);

  js_value_t *global;
  err = js_get_global(env, &global);
  assert(err == 0);

  js_value_t *args[1];

  err = js_create_int32(env, linger, &args[0]);
  assert(err == 0);

  err = js_call_function(env, global, fn, 1, args, NULL);
  (void) err;

  err = js_close_handle_scope(env, scope);
  assert(err == 0);

  bare_thread_t *threads = runtime->threads;

  while (threads) {
    bare_thread_t *thread = threads;

    threads = thread->next;

    err = bare_thread_suspend(thread, linger);
    assert(err == 0);
  }

  bare_runtime__invoke_callback_if_main_thread(runtime, suspend, linger);
}

static inline void
bare_runtime__on_idle(bare_runtime_t *runtime) {
  int err;

  if (
    runtime->state != bare_runtime_state_suspending &&
    runtime->state != bare_runtime_state_idle &&
    runtime->state != bare_runtime_state_awake
  ) return;

  runtime->state = bare_runtime_state_suspended;

  uv_ref((uv_handle_t *) &runtime->signal);

  err = uv_timer_stop(&runtime->timeout);
  assert(err == 0);

  js_env_t *env = runtime->env;

  js_handle_scope_t *scope;
  err = js_open_handle_scope(env, &scope);
  assert(err == 0);

  js_value_t *exports;
  err = js_get_reference_value(env, runtime->exports, &exports);
  assert(err == 0);

  js_value_t *fn;
  err = js_get_named_property(env, exports, "onidle", &fn);
  assert(err == 0);

  js_value_t *global;
  err = js_get_global(env, &global);
  assert(err == 0);

  err = js_call_function(env, global, fn, 0, NULL, NULL);
  (void) err;

  err = js_close_handle_scope(env, scope);
  assert(err == 0);

  bare_runtime__invoke_callback_if_main_thread(runtime, idle);
}

static void
bare_runtime__on_timeout(uv_timer_t *handle) {
  bare_runtime__on_idle((bare_runtime_t *) handle->data);
}

static inline void
bare_runtime__on_wakeup(bare_runtime_t *runtime, int deadline) {
  int err;

  if (
    runtime->state != bare_runtime_state_suspending &&
    runtime->state != bare_runtime_state_idle &&
    runtime->state != bare_runtime_state_suspended &&
    runtime->state != bare_runtime_state_awake
  ) return;

  runtime->state = bare_runtime_state_awake;

  uv_unref((uv_handle_t *) &runtime->signal);

  err = uv_timer_start(&runtime->timeout, bare_runtime__on_timeout, (uint64_t) deadline, 0);
  assert(err == 0);

  js_env_t *env = runtime->env;

  js_handle_scope_t *scope;
  err = js_open_handle_scope(env, &scope);
  assert(err == 0);

  js_value_t *exports;
  err = js_get_reference_value(env, runtime->exports, &exports);
  assert(err == 0);

  js_value_t *fn;
  err = js_get_named_property(env, exports, "onwakeup", &fn);
  assert(err == 0);

  js_value_t *global;
  err = js_get_global(env, &global);
  assert(err == 0);

  js_value_t *args[1];

  err = js_create_int32(env, deadline, &args[0]);
  assert(err == 0);

  err = js_call_function(env, global, fn, 1, args, NULL);
  (void) err;

  err = js_close_handle_scope(env, scope);
  assert(err == 0);

  bare_thread_t *threads = runtime->threads;

  while (threads) {
    bare_thread_t *thread = threads;

    threads = thread->next;

    err = bare_thread_wakeup(thread, deadline);
    assert(err == 0);
  }

  bare_runtime__invoke_callback_if_main_thread(runtime, wakeup, deadline);
}

static inline void
bare_runtime__on_resume(bare_runtime_t *runtime) {
  int err;

  if (
    runtime->state != bare_runtime_state_suspending &&
    runtime->state != bare_runtime_state_idle &&
    runtime->state != bare_runtime_state_suspended &&
    runtime->state != bare_runtime_state_awake
  ) return;

  runtime->state = bare_runtime_state_active;

  uv_unref((uv_handle_t *) &runtime->signal);

  err = uv_timer_stop(&runtime->timeout);
  assert(err == 0);

  js_env_t *env = runtime->env;

  js_handle_scope_t *scope;
  err = js_open_handle_scope(env, &scope);
  assert(err == 0);

  js_value_t *exports;
  err = js_get_reference_value(env, runtime->exports, &exports);
  assert(err == 0);

  js_value_t *fn;
  err = js_get_named_property(env, exports, "onresume", &fn);
  assert(err == 0);

  js_value_t *global;
  err = js_get_global(env, &global);
  assert(err == 0);

  err = js_call_function(env, global, fn, 0, NULL, NULL);
  (void) err;

  err = js_close_handle_scope(env, scope);
  assert(err == 0);

  bare_thread_t *threads = runtime->threads;

  while (threads) {
    bare_thread_t *thread = threads;

    threads = thread->next;

    err = bare_thread_resume(thread);
    assert(err == 0);
  }

  bare_runtime__invoke_callback_if_main_thread(runtime, resume);
}

static inline void
bare_runtime__on_terminate(bare_runtime_t *runtime) {
  int err;

  if (runtime->state == bare_runtime_state_exiting) return;

  js_env_t *env = runtime->env;

  js_handle_scope_t *scope;
  err = js_open_handle_scope(env, &scope);
  assert(err == 0);

  js_value_t *exports;
  err = js_get_reference_value(env, runtime->exports, &exports);
  assert(err == 0);

  js_value_t *exit;
  err = js_get_named_property(env, exports, "exit", &exit);
  assert(err == 0);

  js_value_t *global;
  err = js_get_global(env, &global);
  assert(err == 0);

  err = js_call_function(env, global, exit, 0, NULL, NULL);
  (void) err;

  err = js_close_handle_scope(env, scope);
  assert(err == 0);
}

static void
bare_runtime__on_signal(uv_async_t *handle) {
  bare_runtime_t *runtime = handle->data;

  if (runtime->state != bare_runtime_state_suspended) uv_unref((uv_handle_t *) handle);

  uv_mutex_lock(&runtime->lock);

  int linger = runtime->linger;
  int deadline = runtime->deadline;

  struct {
    bool suspend;
    bool resuspend;
    bool wakeup;
    bool resume;
    bool terminate;
  } transitions;

  memcpy(&transitions, &runtime->transitions, sizeof(runtime->transitions));

  memset(&runtime->transitions, 0, sizeof(runtime->transitions));

  uv_mutex_unlock(&runtime->lock);

  if (transitions.terminate) bare_runtime__on_terminate(runtime);
  else {
    if (transitions.suspend) bare_runtime__on_suspend(runtime, linger);

    if (transitions.wakeup) bare_runtime__on_wakeup(runtime, deadline);

    if (transitions.resume) {
      bare_runtime__on_resume(runtime);

      if (transitions.resuspend) bare_runtime__on_suspend(runtime, linger);
    }
  }
}

static inline bool
bare_runtime__pending_transitions(bare_runtime_t *runtime) {
  return (
    runtime->transitions.suspend ||
    runtime->transitions.wakeup ||
    runtime->transitions.resume ||
    runtime->transitions.terminate
  );
}

static inline bool
bare_runtime__has_pending_transitions(bare_runtime_t *runtime) {
  uv_mutex_lock(&runtime->lock);

  bool pending = bare_runtime__pending_transitions(runtime);

  uv_mutex_unlock(&runtime->lock);

  return pending;
}

static inline bool
bare_runtime__close_transitions(bare_runtime_t *runtime) {
  uv_mutex_lock(&runtime->lock);

  bool pending = bare_runtime__pending_transitions(runtime);

  if (!pending) runtime->closed = true;

  uv_mutex_unlock(&runtime->lock);

  return !pending;
}

#if !BARE_DYNAMIC_ADDONS || !BARE_FILE_SYSTEM_MODULES
static js_value_t *
bare_runtime__unsupported(js_env_t *env, js_callback_info_t *info) {
  int err;

  err = js_throw_error(env, uv_err_name(UV_ENOSYS), uv_strerror(UV_ENOSYS));
  assert(err == 0);

  return NULL;
}
#endif

static js_value_t *
bare_runtime__load_static_addon(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  js_value_t *argv[2];
  size_t argc = 2;

  err = js_get_callback_info(env, info, &argc, argv, NULL, (void **) &runtime);
  assert(err == 0);

  assert(argc == 2);

  bare_runtime__string_buffer_t specifier_buffer;
  utf8_t *specifier = bare_runtime__get_string(env, argv[1], specifier_buffer);
  if (specifier == NULL) return NULL;

  bare_addon_t *node = bare_addon_load_static(runtime, (char *) specifier);

  bare_runtime__free_string(specifier, specifier_buffer);

  if (node == NULL) return NULL;

  err = js_wrap(env, argv[0], (void *) node, NULL, NULL, NULL);
  assert(err == 0);

  err = js_add_type_tag(env, argv[0], &bare_runtime__addon_tag);
  assert(err == 0);

  return NULL;
}

#if BARE_DYNAMIC_ADDONS
static js_value_t *
bare_runtime__load_dynamic_addon(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  js_value_t *argv[2];
  size_t argc = 2;

  err = js_get_callback_info(env, info, &argc, argv, NULL, (void **) &runtime);
  assert(err == 0);

  assert(argc == 2);

  bare_runtime__string_buffer_t specifier_buffer;
  utf8_t *specifier = bare_runtime__get_string(env, argv[1], specifier_buffer);
  if (specifier == NULL) return NULL;

  bare_process_t *previous = bare_addon_attach(runtime);

  bare_addon_t *node = bare_addon_load_dynamic(runtime, (char *) specifier);

  bare_addon_detach(previous);

  bare_runtime__free_string(specifier, specifier_buffer);

  if (node == NULL) return NULL;

  err = js_wrap(env, argv[0], (void *) node, NULL, NULL, NULL);
  assert(err == 0);

  err = js_add_type_tag(env, argv[0], &bare_runtime__addon_tag);
  assert(err == 0);

  return NULL;
}
#endif

static js_value_t *
bare_runtime__seal_addons(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  err = js_get_callback_info(env, info, NULL, NULL, NULL, (void **) &runtime);
  assert(err == 0);

  bare_addon_seal(runtime->process);

  return NULL;
}

static js_value_t *
bare_runtime__addons_sealed(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  err = js_get_callback_info(env, info, NULL, NULL, NULL, (void **) &runtime);
  assert(err == 0);

  js_value_t *result;
  err = js_get_boolean(env, bare_addon_sealed(runtime->process), &result);
  assert(err == 0);

  return result;
}

static js_value_t *
bare_runtime__addon_loaded(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  js_value_t *argv[1];
  size_t argc = 1;

  err = js_get_callback_info(env, info, &argc, argv, NULL, (void **) &runtime);
  assert(err == 0);

  assert(argc == 1);

  bare_runtime__string_buffer_t specifier_buffer;
  utf8_t *specifier = bare_runtime__get_string(env, argv[0], specifier_buffer);
  if (specifier == NULL) return NULL;

  bool loaded = bare_addon_loaded(runtime->process, (char *) specifier);

  bare_runtime__free_string(specifier, specifier_buffer);

  js_value_t *result;
  err = js_get_boolean(env, loaded, &result);
  assert(err == 0);

  return result;
}

static js_value_t *
bare_runtime__init_addon(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  js_value_t *argv[2];
  size_t argc = 2;

  err = js_get_callback_info(env, info, &argc, argv, NULL, (void **) &runtime);
  assert(err == 0);

  assert(argc == 2);

  if (!bare_runtime__check_type(env, argv[0], &bare_runtime__addon_tag, "an addon")) {
    return NULL;
  }

  js_escapable_handle_scope_t *scope;
  err = js_open_escapable_handle_scope(env, &scope);
  assert(err == 0);

  bare_addon_t *node;
  err = js_unwrap(env, argv[0], (void **) &node);
  assert(err == 0);

  js_value_t *exports = argv[1];

  bare_process_t *previous = bare_addon_attach(runtime);

  exports = node->exports(env, exports);

  bare_addon_detach(previous);

  err = js_escape_handle(env, scope, exports, &exports);
  assert(err == 0);

  err = js_close_escapable_handle_scope(env, scope);
  assert(err == 0);

  return exports;
}

static js_value_t *
bare_runtime__terminate(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  err = js_get_callback_info(env, info, NULL, NULL, NULL, (void **) &runtime);
  assert(err == 0);

  err = js_terminate_execution(env);
  assert(err == 0);

  if (runtime->state == bare_runtime_state_exiting) return NULL;

  runtime->state = bare_runtime_state_terminated;

  uv_stop(runtime->loop);

  return NULL;
}

static js_value_t *
bare_runtime__abort(js_env_t *env, js_callback_info_t *info) {
#ifdef _WIN32
  // The debug runtime reports abort() in a dialog that blocks until someone
  // dismisses it, so the process is ended on the spot instead.
  __fastfail(FAST_FAIL_FATAL_APP_EXIT);
#else
  abort();
#endif
}

static js_value_t *
bare_runtime__suspend(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  js_value_t *argv[1];
  size_t argc = 1;

  err = js_get_callback_info(env, info, &argc, argv, NULL, (void **) &runtime);
  assert(err == 0);

  assert(argc == 1);

  int32_t linger;
  err = js_get_value_int32(env, argv[0], &linger);
  assert(err == 0);

  uv_ref((uv_handle_t *) &runtime->signal);

  err = bare_runtime_suspend(runtime, linger);
  assert(err == 0);

  return NULL;
}

static js_value_t *
bare_runtime__wakeup(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  js_value_t *argv[1];
  size_t argc = 1;

  err = js_get_callback_info(env, info, &argc, argv, NULL, (void **) &runtime);
  assert(err == 0);

  assert(argc == 1);

  int32_t deadline;
  err = js_get_value_int32(env, argv[0], &deadline);
  assert(err == 0);

  uv_ref((uv_handle_t *) &runtime->signal);

  err = bare_runtime_wakeup(runtime, deadline);
  assert(err == 0);

  return NULL;
}

static js_value_t *
bare_runtime__idle(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  err = js_get_callback_info(env, info, NULL, NULL, NULL, (void **) &runtime);
  assert(err == 0);

  if (
    runtime->state != bare_runtime_state_suspending &&
    runtime->state != bare_runtime_state_awake
  ) return NULL;

  runtime->state = bare_runtime_state_idle;

  err = uv_timer_start(&runtime->timeout, bare_runtime__on_timeout, 0, 0);
  assert(err == 0);

  return NULL;
}

static js_value_t *
bare_runtime__resume(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  err = js_get_callback_info(env, info, NULL, NULL, NULL, (void **) &runtime);
  assert(err == 0);

  uv_ref((uv_handle_t *) &runtime->signal);

  err = bare_runtime_resume(runtime);
  assert(err == 0);

  return NULL;
}

static void
bare_runtime__on_thread_finalize(js_env_t *env, void *data, void *finalize_hint) {
  bare_thread_release((bare_runtime_t *) finalize_hint, (bare_thread_t *) data);
}

static js_value_t *
bare_runtime__setup_thread(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  size_t argc = 6;
  js_value_t *argv[6];

  err = js_get_callback_info(env, info, &argc, argv, NULL, (void **) &runtime);
  assert(err == 0);

  assert(argc == 6);

  bare_runtime__string_buffer_t filename_buffer;
  utf8_t *filename = bare_runtime__get_string(env, argv[1], filename_buffer);
  if (filename == NULL) return NULL;

  bare_runtime__string_buffer_t mount_buffer;
  utf8_t *mount = NULL;
  bool has_mount;

  err = js_is_string(env, argv[5], &has_mount);
  assert(err == 0);

  if (has_mount) {
    mount = bare_runtime__get_string(env, argv[5], mount_buffer);

    if (mount == NULL) {
      bare_runtime__free_string(filename, filename_buffer);

      return NULL;
    }
  }

  bare_source_t source = {bare_source_none};
  bool has_source;

  err = js_is_sharedarraybuffer(env, argv[2], &has_source);
  assert(err == 0);

  if (has_source) {
    source.type = bare_source_sharedarraybuffer;

    err = js_get_sharedarraybuffer_backing_store(env, argv[2], &source.backing_store);
    assert(err == 0);
  }

  bare_data_t data = {bare_data_none};
  bool has_data;

  err = js_is_sharedarraybuffer(env, argv[3], &has_data);
  assert(err == 0);

  if (has_data) {
    data.type = bare_data_sharedarraybuffer;

    err = js_get_sharedarraybuffer_backing_store(env, argv[3], &data.backing_store);
    assert(err == 0);
  }

  uint32_t stack_size;
  err = js_get_value_uint32(env, argv[4], &stack_size);
  assert(err == 0);

  bare_thread_t *thread;
  err = bare_thread_create(runtime, (char *) filename, (char *) mount, source, data, stack_size, &thread);

  bare_runtime__free_string(filename, filename_buffer);

  if (mount) bare_runtime__free_string(mount, mount_buffer);

  if (err < 0) return NULL;

  err = js_wrap(env, argv[0], (void *) thread, bare_runtime__on_thread_finalize, (void *) runtime, NULL);
  assert(err == 0);

  err = js_add_type_tag(env, argv[0], &bare_runtime__thread_tag);
  assert(err == 0);

  return NULL;
}

static js_value_t *
bare_runtime__join_thread(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  size_t argc = 1;
  js_value_t *argv[1];

  err = js_get_callback_info(env, info, &argc, argv, NULL, (void **) &runtime);
  assert(err == 0);

  assert(argc == 1);

  if (!bare_runtime__check_type(env, argv[0], &bare_runtime__thread_tag, "a thread")) {
    return NULL;
  }

  js_handle_scope_t *scope;
  err = js_open_handle_scope(env, &scope);
  assert(err == 0);

  bare_thread_t *thread;
  err = js_unwrap(env, argv[0], (void **) &thread);
  assert(err == 0);

  bare_thread_join(runtime, thread);

  err = js_close_handle_scope(env, scope);
  assert(err == 0);

  return NULL;
}

static js_value_t *
bare_runtime__thread_joined(js_env_t *env, js_callback_info_t *info) {
  int err;

  size_t argc = 1;
  js_value_t *argv[1];

  err = js_get_callback_info(env, info, &argc, argv, NULL, NULL);
  assert(err == 0);

  assert(argc == 1);

  if (!bare_runtime__check_type(env, argv[0], &bare_runtime__thread_tag, "a thread")) {
    return NULL;
  }

  bare_thread_t *thread;
  err = js_unwrap(env, argv[0], (void **) &thread);
  assert(err == 0);

  js_value_t *result;
  err = js_get_boolean(env, bare_thread_joined(thread), &result);
  assert(err == 0);

  return result;
}

static js_value_t *
bare_runtime__suspend_thread(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  size_t argc = 2;
  js_value_t *argv[2];

  err = js_get_callback_info(env, info, &argc, argv, NULL, (void **) &runtime);
  assert(err == 0);

  assert(argc == 2);

  if (!bare_runtime__check_type(env, argv[0], &bare_runtime__thread_tag, "a thread")) {
    return NULL;
  }

  js_handle_scope_t *scope;
  err = js_open_handle_scope(env, &scope);
  assert(err == 0);

  bare_thread_t *thread;
  err = js_unwrap(env, argv[0], (void **) &thread);
  assert(err == 0);

  int32_t linger;
  err = js_get_value_int32(env, argv[1], &linger);
  assert(err == 0);

  err = bare_thread_suspend(thread, linger);
  assert(err == 0);

  err = js_close_handle_scope(env, scope);
  assert(err == 0);

  return NULL;
}

static js_value_t *
bare_runtime__wakeup_thread(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  size_t argc = 2;
  js_value_t *argv[2];

  err = js_get_callback_info(env, info, &argc, argv, NULL, (void **) &runtime);
  assert(err == 0);

  assert(argc == 2);

  if (!bare_runtime__check_type(env, argv[0], &bare_runtime__thread_tag, "a thread")) {
    return NULL;
  }

  js_handle_scope_t *scope;
  err = js_open_handle_scope(env, &scope);
  assert(err == 0);

  bare_thread_t *thread;
  err = js_unwrap(env, argv[0], (void **) &thread);
  assert(err == 0);

  int32_t deadline;
  err = js_get_value_int32(env, argv[1], &deadline);
  assert(err == 0);

  err = bare_thread_wakeup(thread, deadline);
  assert(err == 0);

  err = js_close_handle_scope(env, scope);
  assert(err == 0);

  return NULL;
}

static js_value_t *
bare_runtime__resume_thread(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  size_t argc = 1;
  js_value_t *argv[1];

  err = js_get_callback_info(env, info, &argc, argv, NULL, (void **) &runtime);
  assert(err == 0);

  assert(argc == 1);

  if (!bare_runtime__check_type(env, argv[0], &bare_runtime__thread_tag, "a thread")) {
    return NULL;
  }

  js_handle_scope_t *scope;
  err = js_open_handle_scope(env, &scope);
  assert(err == 0);

  bare_thread_t *thread;
  err = js_unwrap(env, argv[0], (void **) &thread);
  assert(err == 0);

  err = bare_thread_resume(thread);
  assert(err == 0);

  err = js_close_handle_scope(env, scope);
  assert(err == 0);

  return NULL;
}

static js_value_t *
bare_runtime__terminate_thread(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  size_t argc = 1;
  js_value_t *argv[1];

  err = js_get_callback_info(env, info, &argc, argv, NULL, (void **) &runtime);
  assert(err == 0);

  assert(argc == 1);

  if (!bare_runtime__check_type(env, argv[0], &bare_runtime__thread_tag, "a thread")) {
    return NULL;
  }

  js_handle_scope_t *scope;
  err = js_open_handle_scope(env, &scope);
  assert(err == 0);

  bare_thread_t *thread;
  err = js_unwrap(env, argv[0], (void **) &thread);
  assert(err == 0);

  err = bare_thread_terminate(thread);
  assert(err == 0);

  err = js_close_handle_scope(env, scope);
  assert(err == 0);

  return NULL;
}

#if BARE_FILE_SYSTEM_MODULES
static js_value_t *
bare_runtime__exists(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  js_value_t *argv[1];
  size_t argc = 1;

  err = js_get_callback_info(env, info, &argc, argv, NULL, (void **) &runtime);
  assert(err == 0);

  assert(argc == 1);

  bare_runtime__string_buffer_t path_buffer;
  utf8_t *path = bare_runtime__get_string(env, argv[0], path_buffer);
  if (path == NULL) return NULL;

  uv_fs_t req;
  uv_fs_stat(runtime->loop, &req, (char *) path, NULL);

  bare_runtime__free_string(path, path_buffer);

  uv_stat_t *st = req.result < 0 ? NULL : req.ptr;

  js_value_t *result;
  err = js_get_boolean(env, st && (st->st_mode & S_IFREG), &result);
  assert(err == 0);

  uv_fs_req_cleanup(&req);

  return result;
}

static js_value_t *
bare_runtime__realpath(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  js_value_t *argv[1];
  size_t argc = 1;

  err = js_get_callback_info(env, info, &argc, argv, NULL, (void **) &runtime);
  assert(err == 0);

  assert(argc == 1);

  bare_runtime__string_buffer_t path_buffer;
  utf8_t *path = bare_runtime__get_string(env, argv[0], path_buffer);
  if (path == NULL) return NULL;

  uv_fs_t req;
  uv_fs_realpath(runtime->loop, &req, (char *) path, NULL);

  bare_runtime__free_string(path, path_buffer);

  err = (int) req.result;

  if (err < 0) {
    uv_fs_req_cleanup(&req);

    goto err;
  }

  js_value_t *result;
  err = js_create_string_utf8(env, (utf8_t *) req.ptr, (size_t) -1, &result);
  assert(err == 0);

  uv_fs_req_cleanup(&req);

  return result;

err:
  err = js_throw_error(env, uv_err_name(err), uv_strerror(err));
  assert(err == 0);

  return NULL;
}

static js_value_t *
bare_runtime__read(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  js_value_t *argv[1];
  size_t argc = 1;

  err = js_get_callback_info(env, info, &argc, argv, NULL, (void **) &runtime);
  assert(err == 0);

  assert(argc == 1);

  bare_runtime__string_buffer_t path_buffer;
  utf8_t *path = bare_runtime__get_string(env, argv[0], path_buffer);
  if (path == NULL) return NULL;

  uv_loop_t *loop = runtime->loop;

  uv_fs_t req;
  uv_fs_open(loop, &req, (char *) path, UV_FS_O_RDONLY, 0, NULL);

  bare_runtime__free_string(path, path_buffer);

  err = (int) req.result;

  uv_fs_req_cleanup(&req);

  if (err < 0) goto err;

  int fd = err;

  uv_fs_fstat(loop, &req, fd, NULL);

  err = (int) req.result;

  if (err < 0) {
    uv_fs_req_cleanup(&req);
    uv_fs_close(loop, &req, fd, NULL);
    uv_fs_req_cleanup(&req);

    goto err;
  }

  uv_stat_t *st = req.ptr;

  size_t len = st->st_size;
  char *base;

  js_value_t *result;
  err = js_create_arraybuffer(env, len, (void **) &base, &result);
  assert(err == 0);

  uv_buf_t buffer = uv_buf_init(base, (unsigned int) len);

  uv_fs_req_cleanup(&req);

  int64_t read = 0;

  while (true) {
    uv_fs_read(loop, &req, fd, &buffer, 1, read, NULL);

    err = (int) req.result;

    uv_fs_req_cleanup(&req);

    if (err < 0) {
      uv_fs_close(loop, &req, fd, NULL);
      uv_fs_req_cleanup(&req);

      goto err;
    }

    int res = err;

    buffer.base += res;
    buffer.len -= (size_t) res;

    read += res;
    if (res == 0 || read == len) break;
  }

  uv_fs_close(loop, &req, fd, NULL);
  uv_fs_req_cleanup(&req);

  return result;

err:
  err = js_throw_error(env, uv_err_name(err), uv_strerror(err));
  assert(err == 0);

  return NULL;
}

static js_value_t *
bare_runtime__list(js_env_t *env, js_callback_info_t *info) {
  int err;

  bare_runtime_t *runtime;

  js_value_t *argv[1];
  size_t argc = 1;

  err = js_get_callback_info(env, info, &argc, argv, NULL, (void **) &runtime);
  assert(err == 0);

  assert(argc == 1);

  bare_runtime__string_buffer_t path_buffer;
  utf8_t *path = bare_runtime__get_string(env, argv[0], path_buffer);
  if (path == NULL) return NULL;

  uv_fs_t req;
  uv_fs_scandir(runtime->loop, &req, (char *) path, 0, NULL);

  bare_runtime__free_string(path, path_buffer);

  err = (int) req.result;

  if (err < 0) {
    uv_fs_req_cleanup(&req);

    goto err;
  }

  js_value_t *names;
  err = js_create_array(env, &names);
  assert(err == 0);

  js_value_t *types;
  err = js_create_array(env, &types);
  assert(err == 0);

  uv_dirent_t entry;

  for (uint32_t i = 0; uv_fs_scandir_next(&req, &entry) == 0; i++) {
    js_value_t *name;
    err = js_create_string_utf8(env, (const utf8_t *) entry.name, (size_t) -1, &name);

    if (err < 0) {
      uv_fs_req_cleanup(&req);

      return NULL;
    }

    err = js_set_element(env, names, i, name);
    assert(err == 0);

    js_value_t *type;
    err = js_create_uint32(env, (uint32_t) entry.type, &type);
    assert(err == 0);

    err = js_set_element(env, types, i, type);
    assert(err == 0);
  }

  uv_fs_req_cleanup(&req);

  js_value_t *result;
  err = js_create_object(env, &result);
  assert(err == 0);

  err = js_set_named_property(env, result, "names", names);
  assert(err == 0);

  err = js_set_named_property(env, result, "types", types);
  assert(err == 0);

  return result;

err:
  err = js_throw_error(env, uv_err_name(err), uv_strerror(err));
  assert(err == 0);

  return NULL;
}
#endif

static js_value_t *
bare_runtime__require(js_env_t *env, js_callback_info_t *info) {
  int err;

  err = js_throw_error(env, NULL, "Cannot require modules from bootstrap script");
  assert(err == 0);

  return NULL;
}

static js_value_t *
bare_runtime__require_addon(js_env_t *env, js_callback_info_t *info) {
  int err;

  js_escapable_handle_scope_t *scope;
  err = js_open_escapable_handle_scope(env, &scope);
  assert(err == 0);

  bare_runtime_t *runtime;

  size_t argc = 1;
  js_value_t *argv[1];

  err = js_get_callback_info(env, info, &argc, argv, NULL, (void **) &runtime);
  assert(err == 0);

  assert(argc == 1);

  js_value_t *exports;
  err = js_get_reference_value(env, runtime->exports, &exports);
  assert(err == 0);

  js_value_t *addon;
  err = js_get_named_property(env, exports, "addon", &addon);
  assert(err == 0);

  js_value_t *global;
  err = js_get_global(env, &global);
  assert(err == 0);

  js_value_t *result;
  err = js_call_function(env, global, addon, 1, argv, &result);
  assert(err == 0);

  err = js_escape_handle(env, scope, result, &result);
  assert(err == 0);

  err = js_close_escapable_handle_scope(env, scope);
  assert(err == 0);

  return result;
}

int
bare_runtime_suspend(bare_runtime_t *runtime, int linger) {
  uv_mutex_lock(&runtime->lock);

  if (runtime->closed) {
    uv_mutex_unlock(&runtime->lock);

    return 0;
  }

  runtime->linger = linger;
  runtime->transitions.suspend = true;
  runtime->transitions.resuspend = true;

  uv_mutex_unlock(&runtime->lock);

  return uv_async_send(&runtime->signal);
}

int
bare_runtime_wakeup(bare_runtime_t *runtime, int deadline) {
  uv_mutex_lock(&runtime->lock);

  if (runtime->closed) {
    uv_mutex_unlock(&runtime->lock);

    return 0;
  }

  runtime->deadline = deadline;
  runtime->transitions.wakeup = true;

  uv_mutex_unlock(&runtime->lock);

  return uv_async_send(&runtime->signal);
}

int
bare_runtime_resume(bare_runtime_t *runtime) {
  uv_mutex_lock(&runtime->lock);

  if (runtime->closed) {
    uv_mutex_unlock(&runtime->lock);

    return 0;
  }

  runtime->transitions.resume = true;
  runtime->transitions.resuspend = false;

  uv_mutex_unlock(&runtime->lock);

  return uv_async_send(&runtime->signal);
}

int
bare_runtime_terminate(bare_runtime_t *runtime) {
  uv_mutex_lock(&runtime->lock);

  if (runtime->closed) {
    uv_mutex_unlock(&runtime->lock);

    return 0;
  }

  runtime->transitions.terminate = true;

  uv_mutex_unlock(&runtime->lock);

  return uv_async_send(&runtime->signal);
}

int
bare_runtime_setup(uv_loop_t *loop, bare_process_t *process, bare_runtime_t *runtime) {
  int err;

  runtime->loop = loop;
  runtime->process = process;
  runtime->threads = NULL;

  bare_process_t *previous = bare_addon_attach(runtime);

  js_env_options_t options = {
    .version = 0,
    .memory_limit = process->options.memory_limit,
  };

  err = js_create_env(runtime->loop, runtime->process->platform, &options, &runtime->env);
  assert(err == 0);

  runtime->state = bare_runtime_state_active;
  runtime->linger = 0;
  runtime->deadline = 0;

  runtime->closed = false;
  runtime->running = false;

  memset(&runtime->transitions, 0, sizeof(runtime->transitions));

  err = uv_async_init(runtime->loop, &runtime->signal, bare_runtime__on_signal);
  assert(err == 0);

  runtime->signal.data = (void *) runtime;

  uv_unref((uv_handle_t *) &runtime->signal);

  err = uv_timer_init(runtime->loop, &runtime->timeout);
  assert(err == 0);

  runtime->timeout.data = (void *) runtime;

  uv_unref((uv_handle_t *) &runtime->timeout);

  err = uv_mutex_init(&runtime->lock);
  assert(err == 0);

  js_env_t *env = runtime->env;

  js_handle_scope_t *scope;
  err = js_open_handle_scope(env, &scope);
  assert(err == 0);

  js_value_t *exports;
  err = js_create_object(env, &exports);
  assert(err == 0);

  err = js_create_reference(env, exports, 1, &runtime->exports);
  assert(err == 0);

  err = js_on_uncaught_exception(env, bare_runtime__on_uncaught_exception, (void *) runtime);
  assert(err == 0);

  err = js_on_unhandled_rejection(env, bare_runtime__on_unhandled_rejection, (void *) runtime);
  assert(err == 0);

  err = js_on_stack_emptied(env, bare_runtime__on_stack_emptied, (void *) runtime);
  assert(err == 0);

  js_value_t *argv;
  err = js_create_array_with_length(env, (size_t) runtime->process->argc, &argv);
  assert(err == 0);

  err = js_set_named_property(env, exports, "argv", argv);
  assert(err == 0);

  for (uint32_t i = 0, n = (uint32_t) runtime->process->argc; i < n; i++) {
    js_value_t *val;
    err = js_create_string_utf8(env, (utf8_t *) runtime->process->argv[i], (size_t) -1, &val);
    assert(err == 0);

    err = js_set_element(env, argv, i, val);
    assert(err == 0);
  }

#define V(name, str) \
  { \
    js_value_t *val; \
    err = js_create_string_utf8(env, (utf8_t *) str, (size_t) -1, &val); \
    assert(err == 0); \
\
    err = js_set_named_property(env, exports, name, val); \
    assert(err == 0); \
  }

  V("platform", BARE_PLATFORM);
  V("arch", BARE_ARCH);
  V("host", BARE_HOST);
#undef V

  js_value_t *pid;
  err = js_create_int32(env, uv_os_getpid(), &pid);
  assert(err == 0);

  err = js_set_named_property(env, exports, "pid", pid);
  assert(err == 0);

  const char *platform_identifier;
  err = js_get_platform_identifier(runtime->process->platform, &platform_identifier);
  assert(err == 0);

  const char *platform_version;
  err = js_get_platform_version(runtime->process->platform, &platform_version);
  assert(err == 0);

  js_value_t *versions;
  err = js_create_object(env, &versions);
  assert(err == 0);

  err = js_set_named_property(env, exports, "versions", versions);
  assert(err == 0);

#define V(name, version) \
  { \
    js_value_t *val; \
    err = js_create_string_utf8(env, (utf8_t *) (version), (size_t) -1, &val); \
    assert(err == 0); \
\
    err = js_set_named_property(env, versions, name, val); \
    assert(err == 0); \
  }

  V("bare", BARE_VERSION);
  V("uv", uv_version_string());
  V(platform_identifier, platform_version);
#undef V

  js_value_t *exit_code;
  err = js_create_int32(env, 0, &exit_code);
  assert(err == 0);

  err = js_set_named_property(env, exports, "exitCode", exit_code);
  assert(err == 0);

#define V(name, fn) \
  { \
    js_value_t *val; \
    err = js_create_function(env, name, (size_t) -1, fn, (void *) runtime, &val); \
    assert(err == 0); \
\
    err = js_set_named_property(env, exports, name, val); \
    assert(err == 0); \
  }

  V("loadStaticAddon", bare_runtime__load_static_addon);
#if BARE_DYNAMIC_ADDONS
  V("loadDynamicAddon", bare_runtime__load_dynamic_addon);
#else
  V("loadDynamicAddon", bare_runtime__unsupported);
#endif
  V("initAddon", bare_runtime__init_addon);
  V("sealAddons", bare_runtime__seal_addons);
  V("addonsSealed", bare_runtime__addons_sealed);
  V("addonLoaded", bare_runtime__addon_loaded);

  V("terminate", bare_runtime__terminate);
  V("abort", bare_runtime__abort);
  V("suspend", bare_runtime__suspend);
  V("wakeup", bare_runtime__wakeup);
  V("idle", bare_runtime__idle);
  V("resume", bare_runtime__resume);

  V("setupThread", bare_runtime__setup_thread);
  V("joinThread", bare_runtime__join_thread);
  V("threadJoined", bare_runtime__thread_joined);
  V("suspendThread", bare_runtime__suspend_thread);
  V("wakeupThread", bare_runtime__wakeup_thread);
  V("resumeThread", bare_runtime__resume_thread);
  V("terminateThread", bare_runtime__terminate_thread);

#if BARE_FILE_SYSTEM_MODULES
  V("exists", bare_runtime__exists);
  V("realpath", bare_runtime__realpath);
  V("read", bare_runtime__read);
  V("list", bare_runtime__list);
#else
  V("exists", bare_runtime__unsupported);
  V("realpath", bare_runtime__unsupported);
  V("read", bare_runtime__unsupported);
  V("list", bare_runtime__unsupported);
#endif
#undef V

#define V(name, bool) \
  { \
    js_value_t *val; \
    err = js_get_boolean(env, bool, &val); \
    assert(err == 0); \
\
    err = js_set_named_property(env, exports, name, val); \
    assert(err == 0); \
  }

  V("isMainThread", bare_runtime__is_main_thread(runtime));
#undef V

#define V(name, value) \
  { \
    js_value_t *val; \
    err = js_create_uint32(env, value, &val); \
    assert(err == 0); \
\
    err = js_set_named_property(env, exports, name, val); \
    assert(err == 0); \
  }

  V("DIRENT_FILE", UV_DIRENT_FILE);
  V("DIRENT_DIR", UV_DIRENT_DIR);
#undef V

  js_value_t *global;
  err = js_get_global(env, &global);
  assert(err == 0);

  err = js_set_named_property(env, global, "global", global);
  assert(err == 0);

  js_value_t *require;
  err = js_create_function(env, "require", (size_t) -1, bare_runtime__require, (void *) runtime, &require);
  assert(err == 0);

  js_value_t *addon;
  err = js_create_function(env, "addon", (size_t) -1, bare_runtime__require_addon, (void *) runtime, &addon);
  assert(err == 0);

  err = js_set_named_property(env, require, "addon", addon);
  assert(err == 0);

  js_value_t *source;
  err = js_create_string_utf8(env, bare_js, bare_js_len, &source);
  assert(err == 0);

  js_value_t *args[2];

  err = js_create_string_utf8(env, (utf8_t *) "bare", (size_t) -1, &args[0]);
  assert(err == 0);

  err = js_create_string_utf8(env, (utf8_t *) "require", (size_t) -1, &args[1]);
  assert(err == 0);

  js_value_t *entry;
  err = js_create_function_with_source(env, NULL, 0, "bare:/bare.js", (size_t) -1, args, 2, 0, source, &entry);
  assert(err == 0);

  args[0] = exports;
  args[1] = require;

  err = js_call_function(env, global, entry, 2, args, NULL);
  assert(err == 0);

  err = js_close_handle_scope(env, scope);
  assert(err == 0);

  bare_addon_detach(previous);

  return 0;
}

int
bare_runtime_teardown(bare_runtime_t *runtime, uv_run_mode mode, int *exit_code) {
  int err;

  bare_process_t *previous = bare_addon_attach(runtime);

  if (runtime->state == bare_runtime_state_exited) goto exited;

  bare_runtime__on_teardown(runtime, exit_code);

  err = js_delete_reference(runtime->env, runtime->exports);
  assert(err == 0);

  err = js_destroy_env(runtime->env);
  assert(err == 0);

  err = uv_run(runtime->loop, UV_RUN_NOWAIT);
  (void) err;

  uv_close((uv_handle_t *) &runtime->signal, NULL);

  uv_close((uv_handle_t *) &runtime->timeout, NULL);

  uv_mutex_destroy(&runtime->lock);

  runtime->state = bare_runtime_state_exited;

exited:
  err = uv_run(runtime->loop, mode);

  if (err > 0) goto done;

  while (runtime->threads) {
    bare_thread_teardown(runtime, runtime->threads);
  }

  // Addons are owned by the process rather than the runtime that loaded them
  // and may only be unloaded once the process itself is torn down, which
  // happens after all its threads have been joined above. Its context outlives
  // them, so that an addon can still read it as it unloads.
  if (bare_runtime__is_main_thread(runtime)) {
    bare_addon_teardown(runtime->process);

    bare_context_teardown(runtime->process);
  }

  err = 0;

done:
  bare_addon_detach(previous);

  return err;
}

int
bare_runtime_exit(bare_runtime_t *runtime, int exit_code) {
  int err;

  js_env_t *env = runtime->env;

  bare_process_t *previous = bare_addon_attach(runtime);

  js_handle_scope_t *scope;
  err = js_open_handle_scope(env, &scope);
  assert(err == 0);

  js_value_t *exports;
  err = js_get_reference_value(env, runtime->exports, &exports);
  assert(err == 0);

  js_value_t *exit;
  err = js_get_named_property(env, exports, "exit", &exit);
  assert(err == 0);

  js_value_t *global;
  err = js_get_global(env, &global);
  assert(err == 0);

  js_value_t *args[1];

  err = js_create_int32(env, exit_code, &args[0]);
  assert(err == 0);

  err = js_call_function(env, global, exit, 1, args, NULL);
  (void) err;

  err = js_close_handle_scope(env, scope);
  assert(err == 0);

  bare_addon_detach(previous);

  return 0;
}

static int
bare_runtime__load(bare_runtime_t *runtime, const char *entry, const char *filename, const char *mount, bare_source_t source, js_value_t **result) {
  int err;

  js_env_t *env = runtime->env;

  bare_process_t *previous = bare_addon_attach(runtime);

  void *scope;

  if (result) {
    err = js_open_escapable_handle_scope(env, (js_escapable_handle_scope_t **) &scope);
    assert(err == 0);
  } else {
    err = js_open_handle_scope(env, (js_handle_scope_t **) &scope);
    assert(err == 0);
  }

  js_value_t *exports;
  err = js_get_reference_value(env, runtime->exports, &exports);
  assert(err == 0);

  js_value_t *load;
  err = js_get_named_property(env, exports, entry, &load);
  assert(err == 0);

  js_value_t *global;
  err = js_get_global(env, &global);
  assert(err == 0);

  js_value_t *args[3];

  err = js_create_string_utf8(env, (utf8_t *) filename, (size_t) -1, &args[0]);
  if (err < 0) goto err;

  if (mount) {
    err = js_create_string_utf8(env, (utf8_t *) mount, (size_t) -1, &args[2]);
    if (err < 0) goto err;
  } else {
    err = js_get_null(env, &args[2]);
    assert(err == 0);
  }

  switch (source.type) {
  case bare_source_none:
  default:
    err = js_get_null(env, &args[1]);
    assert(err == 0);
    break;

  case bare_source_buffer:
    err = js_create_external_arraybuffer(env, source.buffer.base, source.buffer.len, NULL, NULL, &args[1]);
    assert(err == 0);
    break;

  case bare_source_sharedarraybuffer:
    err = js_create_sharedarraybuffer_with_backing_store(env, source.backing_store, NULL, NULL, &args[1]);
    assert(err == 0);

    err = js_release_arraybuffer_backing_store(env, source.backing_store);
    assert(err == 0);
    break;
  }

  err = js_call_function(env, global, load, 3, args, result);

  if (result && err == 0) {
    err = js_escape_handle(env, (js_escapable_handle_scope_t *) scope, *result, result);
    assert(err == 0);
  }

  if (result) {
    err = js_close_escapable_handle_scope(env, (js_escapable_handle_scope_t *) scope);
    assert(err == 0);
  } else {
    err = js_close_handle_scope(env, (js_handle_scope_t *) scope);
    assert(err == 0);
  }

  bare_addon_detach(previous);

  return 0;

err:
  if (result) {
    err = js_close_escapable_handle_scope(env, (js_escapable_handle_scope_t *) scope);
    assert(err == 0);
  } else {
    err = js_close_handle_scope(env, (js_handle_scope_t *) scope);
    assert(err == 0);
  }

  bare_addon_detach(previous);

  return -1;
}

int
bare_runtime_load(bare_runtime_t *runtime, const char *filename, bare_source_t source, js_value_t **result) {
  return bare_runtime__load(runtime, "load", filename, NULL, source, result);
}

int
bare_runtime_load_thread(bare_runtime_t *runtime, const char *filename, const char *mount, bare_source_t source) {
  return bare_runtime__load(runtime, "loadThread", filename, mount, source, NULL);
}

int
bare_runtime_attach(bare_runtime_t *runtime, bare_process_t **previous) {
  switch (runtime->state) {
  case bare_runtime_state_terminated:
  case bare_runtime_state_exiting:
  case bare_runtime_state_exited:
    return -1;

  default:
    *previous = bare_addon_attach(runtime);

    return 0;
  }
}

int
bare_runtime_detach(bare_runtime_t *runtime, bare_process_t *previous) {
  if (bare_addon_current() != runtime->process) return -1;

  bare_addon_detach(previous);

  return 0;
}

int
bare_runtime_poll(bare_runtime_t *runtime, int *timeout) {
  int err;

  err = bare_runtime_run(runtime, UV_RUN_NOWAIT);
  if (err <= 0) goto exited;

  if (timeout) *timeout = uv_backend_timeout(runtime->loop);

  return err;

exited:
  if (timeout) *timeout = 0;

  return err;
}

int
bare_runtime_run(bare_runtime_t *runtime, uv_run_mode mode) {
  int err;

  bare_process_t *previous = bare_addon_attach(runtime);

  bool running = runtime->running;

  runtime->running = true;

  for (;;) {
    err = uv_run(runtime->loop, mode);

    // The signal handle is unreferenced while active, so a transition sent
    // just before the loop ran out of work is never polled for.
    if (err == 0 && bare_runtime__has_pending_transitions(runtime)) {
      bare_runtime__on_signal(&runtime->signal);

      continue;
    }

    if (runtime->state == bare_runtime_state_terminated) break;

    if (runtime->state == bare_runtime_state_idle) {
      bare_runtime__on_idle(runtime);
    } else if (err > 0) {
      goto done;
    } else if (runtime->state == bare_runtime_state_suspending || runtime->state == bare_runtime_state_awake) {
      bare_runtime__on_idle(runtime);
    } else {
      bare_runtime__on_before_exit(runtime);
    }

    if (runtime->state == bare_runtime_state_terminated) break;

    if (!uv_loop_alive(runtime->loop) && bare_runtime__close_transitions(runtime)) break;
  }

  bare_runtime__on_exit(runtime);

  err = 0;

done:
  runtime->running = running;

  bare_addon_detach(previous);

  return err;
}
