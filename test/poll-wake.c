#include <assert.h>
#include <bare.h>
#include <js.h>
#include <string.h>
#include <uv.h>

#ifndef _WIN32
#include <poll.h>
#endif

// A host loop that polls a process sleeps for as long as it was told to, but
// JavaScript may run outside of the loop in between, such as from a callback of
// the toolkit the host integrates with, and start a timer that ends sooner. The
// process must then wake the host, or the timer waits for the full sleep.

static const char *code =
  "const keep = setTimeout(() => {}, 60000)\n"
  "globalThis.later = () => setTimeout(() => clearTimeout(keep), 10)\n";

int
main(int argc, char *argv[]) {
#ifdef _WIN32
  return 0;
#else
  int e;

  argc = 0;
  argv = NULL;

  argv = uv_setup_args(argc, argv);

  uv_loop_t *loop = uv_default_loop();

  js_platform_t *platform;
  e = js_create_platform(loop, NULL, &platform);
  assert(e == 0);

  js_env_t *env;

  bare_t *bare;
  e = bare_setup(loop, platform, &env, argc, (const char **) argv, NULL, &bare);
  assert(e == 0);

  uv_buf_t source = uv_buf_init((char *) code, strlen(code));

  e = bare_load(bare, "/test.js", &source, NULL);
  assert(e == 0);

  int timeout;
  e = bare_poll(bare, &timeout);
  assert(e > 0);

  assert(timeout > 1000);

  uint64_t started = uv_hrtime();

  {
    js_handle_scope_t *scope;
    e = js_open_handle_scope(env, &scope);
    assert(e == 0);

    js_value_t *global;
    e = js_get_global(env, &global);
    assert(e == 0);

    js_value_t *later;
    e = js_get_named_property(env, global, "later", &later);
    assert(e == 0);

    e = js_call_function(env, global, later, 0, NULL, NULL);
    assert(e == 0);

    e = js_close_handle_scope(env, scope);
    assert(e == 0);
  }

  // Sleep as a host would, for the timeout it was given before the call.
  struct pollfd fd = {.fd = uv_backend_fd(loop), .events = POLLIN};

  e = poll(&fd, 1, timeout);
  assert(e == 1);

  while (true) {
    e = bare_poll(bare, &timeout);
    if (e == 0) break;

    struct pollfd fd = {.fd = uv_backend_fd(loop), .events = POLLIN};

    poll(&fd, 1, timeout);
  }

  uint64_t elapsed = (uv_hrtime() - started) / 1000000;

  assert(elapsed < 5000);

  int exit_code = 0;

  e = bare_teardown(bare, UV_RUN_DEFAULT, &exit_code);
  assert(e == 0);
  assert(exit_code == 0);

  e = js_destroy_platform(platform);
  assert(e == 0);

  e = uv_run(loop, UV_RUN_DEFAULT);
  assert(e == 0);

  return 0;
#endif
}
