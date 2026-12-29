#include "../python/py_common.h"
#include "../python/py_text.h"
#include <zx.h>

enum { SIMPLE, FIFO, LIFO, PRIORITY };

static Value simple_type, errors;

static Value construct_error(Value name, Value args) {
  return zx_props("kind", name, "$type", zx_get(errors, name), "args",
                  py_tuple_from_array(py_to_array(args)), "message",
                  zx_length(args) ? zx_get(args, 0) : zx(""));
}

/* A bare raise of Empty, Full or ShutDown has no positional arguments. */
static void raise_queue_error(const char *kind) {
  zxv_throw(construct_error(zx(kind), zx_array()));
}

static Value size(Value self, Value args) {
  (void)args;
  return zx(zx_length(zx_get(self, "$items")) - zx_number(zx_get(self, "$head")));
}

static Value empty(Value self, Value args) {
  return zx_bool(!zx_truth(size(self, args)));
}

static Value full(Value self, Value args) {
  double limit = zx_number(zx_get(self, "maxsize"));
  return zx_bool(limit > 0 && zx_number(size(self, args)) >= limit);
}

/* A negative timeout is invalid even when the operation can proceed.
 * Only a call that would actually wait needs a scheduler. */
static void check_wait(Value block, Value timeout, int blocked, const char *kind) {
  if (!py_truth(block)) {
    if (blocked) {
      raise_queue_error(kind);
    }
    return;
  }
  if (!py_absent(timeout)) {
    if (!py_is_real(timeout)) {
      py_throw_val("TypeError", zx_join("'<' not supported between instances of '",
                                        py_type_name(timeout), "' and 'int'"));
    }
    double seconds = zx_number(timeout);
    if (seconds < 0) {
      py_throw("ValueError", "'timeout' must be a non-negative number");
    }
    if (blocked && seconds == 0) {
      raise_queue_error(kind);
    }
  }
  if (blocked) {
    py_throw("NotImplementedError", "blocking queue waits require a scheduler");
  }
}

/* Clearing consumed slots releases references immediately. Copy the live
 * suffix only after at least as many slots have been consumed as remain. */
static Value fifo_take(Value self, Value data) {
  size_t head = (size_t)zx_number(zx_get(self, "$head"));
  size_t length = (size_t)zx_length(data);
  Value item = zx_get(data, head);
  head++;
  if (head == length) {
    zx_set(self, "$items", zx_array());
    head = 0;
  } else if (head >= 64 && head >= length - head) {
    zx_set(self, "$items", zx_method(data, "slice", head));
    head = 0;
  } else {
    zx_set(data, head - 1, zx_null());
  }
  zx_set(self, "$head", head);
  return item;
}

static Value enqueue(Value self, Value args) {
  if (zx_truth(zx_get(self, "is_shutdown"))) {
    raise_queue_error("ShutDown");
  }
  Value kw;
  size_t n = py_split_args(args, &kw);
  Value item = py_require_arg(args, n, 0, kw, "item");
  double limit = zx_number(zx_get(self, "maxsize"));
  if (limit > 0) {
    check_wait(py_arg(args, n, 1, kw, "block", zx_bool(1)),
               py_arg(args, n, 2, kw, "timeout", zx_null()),
               zx_number(size(self, args)) >= limit, "Full");
  }
  Value data = zx_get(self, "$items");
  int mode = (int)zx_number(zx_get(self, "$mode"));
  if (mode == PRIORITY) {
    zxv_call2(zxv_import("./heapq.c", "heappush"), data, item);
  } else {
    zxv_append(data, item);
  }
  zx_set(self, "unfinished_tasks", zx_number(zx_get(self, "unfinished_tasks")) + 1);
  return zx_null();
}

static Value dequeue(Value self, Value args) {
  Value data = zx_get(self, "$items");
  int blocked = !zx_length(data);
  if (blocked && zx_truth(zx_get(self, "is_shutdown"))) {
    raise_queue_error("ShutDown");
  }
  Value kw;
  size_t n = py_split_args(args, &kw);
  check_wait(py_arg(args, n, 0, kw, "block", zx_bool(1)),
             py_arg(args, n, 1, kw, "timeout", zx_null()), blocked, "Empty");
  int mode = (int)zx_number(zx_get(self, "$mode"));
  if (mode == PRIORITY) {
    return zxv_call1(zxv_import("./heapq.c", "heappop"), data);
  }
  return mode == LIFO ? py_list_pop(data) : fifo_take(self, data);
}

/* Queue's nowait methods have Python signatures, unlike SimpleQueue's
 * builtins. Reject bad calls before inspecting or changing queue state. */
static Value nowait_args(Value args, int put) {
  Value kw;
  size_t n = py_split_args(args, &kw);
  const char *method = put ? "Queue.put_nowait()" : "Queue.get_nowait()";
  if (!py_absent(kw)) {
    Value keys = zxv_keys(kw);
    for (size_t i = 0; i < (size_t)zx_length(keys); i++) {
      Value key = zx_get(keys, i);
      if (!put || !zx_equal(key, "item")) {
        py_throw_val(
            "TypeError",
            zx_join(method, " got an unexpected keyword argument '", key, "'"));
      }
      if (n) {
        py_throw("TypeError",
                 "Queue.put_nowait() got multiple values for argument 'item'");
      }
    }
  }
  if (n > (size_t)put) {
    py_throw_val("TypeError", zx_join(method,
                                      put ? " takes 2 positional arguments but "
                                          : " takes 1 positional argument but ",
                                      py_digits(n + 1), " were given"));
  }
  if (!put) {
    return zx_null();
  }
  Value item = py_arg(args, n, 0, kw, "item", zx_undefined());
  if (zx_equal(item, zx_undefined())) {
    py_throw("TypeError",
             "Queue.put_nowait() missing 1 required positional argument: 'item'");
  }
  return item;
}

static Value put_nowait(Value self, Value args) {
  return enqueue(self, zx_list(nowait_args(args, 1), zx_bool(0)));
}

static Value get_nowait(Value self, Value args) {
  if (zx_length(args)) {
    nowait_args(args, 0);
  }
  return dequeue(self, zx_list(zx_bool(0)));
}

static Value task_done(Value self, Value args) {
  (void)args;
  double n = zx_number(zx_get(self, "unfinished_tasks"));
  if (n <= 0) {
    py_throw("ValueError", "task_done() called too many times");
  }
  zx_set(self, "unfinished_tasks", n - 1);
  return zx_null();
}

static Value join_queue(Value self, Value args) {
  (void)args;
  if (zx_truth(zx_get(self, "unfinished_tasks"))) {
    py_throw("NotImplementedError", "blocking join requires a scheduler");
  }
  return zx_null();
}

static Value shutdown_queue(Value self, Value args) {
  Value kw;
  size_t n = py_split_args(args, &kw);
  zx_set(self, "is_shutdown", zx_bool(1));
  if (zx_truth(py_arg(args, n, 0, kw, "immediate", zx_bool(0)))) {
    double pending =
        zx_number(zx_get(self, "unfinished_tasks")) - zx_number(size(self, args));
    zx_set(self, "unfinished_tasks", pending < 0 ? 0 : pending);
    zx_set(self, "$head", 0);
    zx_set(self, "$items", zx_array());
  }
  return zx_null();
}

static const char *const simple_methods[] = {"put",        "put_nowait", "get",
                                             "get_nowait", "qsize",      "empty"};

static void simple_arguments(Value name, size_t n, Value kw, size_t keys) {
  int put = !zx_equal(name, "get");
  size_t limit = zx_equal(name, "put_nowait") ? 1 : put ? 3 : 2;
  if (n + keys > limit) {
    py_throw_val("TypeError", zx_join(name, "() takes at most ", py_digits(limit),
                                      limit == 1 ? " argument (" : " arguments (",
                                      py_digits(n + keys), " given)"));
  }
  if (put && !n && (py_absent(kw) || zx_equal(zx_get(kw, "item"), zx_undefined()))) {
    py_throw_val("TypeError",
                 zx_join(name, "() missing required argument 'item' (pos 1)"));
  }
  if (keys) {
    const char *const parameters[] = {"item", "block", "timeout"};
    const char *const *names = parameters + (put ? 0 : 1);
    Value options = zxv_keys(kw);
    for (size_t i = 0; i < keys; i++) {
      Value key = zx_get(options, i);
      size_t position = 0;
      while (position < limit && !zx_equal(key, names[position])) {
        position++;
      }
      if (position == limit) {
        py_throw_val(
            "TypeError",
            zx_join(name, "() got an unexpected keyword argument '", key, "'"));
      }
      if (position < n) {
        py_throw_val("TypeError",
                     zx_join("argument for ", name, "() given by name ('", key,
                             "') and position (", py_digits(position + 1), ")"));
      }
    }
  }
}

/* SimpleQueue converts a blocking get's timeout before removing an item,
 * even when an item is already available. */
static Value simple_timeout(Value timeout) {
  if (py_absent(timeout)) {
    return timeout;
  }
  if (!py_is_real(timeout)) {
    if (!zx_equal(zxv_typeof(zx_get(timeout, "__index__")), "function")) {
      py_throw_val("TypeError",
                   zx_join("'", py_type_name(timeout),
                           "' object cannot be interpreted as an integer"));
    }
    timeout = zxv_method0(timeout, "__index__");
    if (!py_is_real(timeout) || py_is_float(timeout)) {
      py_throw_val("TypeError", zx_join("__index__ returned non-int (type ",
                                        py_type_name(timeout), ")"));
    }
  }
  double seconds = zx_number(timeout);
  if (isnan(seconds)) {
    py_throw("ValueError", "Invalid value NaN (not a number)");
  }
  if (fabs(seconds) >= 9223372036.854776) {
    py_throw("OverflowError", "timestamp out of range for platform time_t");
  }
  if (seconds < 0) {
    py_throw("ValueError", "'timeout' must be a non-negative number");
  }
  return zx(seconds);
}

/* Bound nonblocking calls need neither a wait policy nor a temporary
 * positional argument list. Keep keyword validation for put_nowait(item=...). */
static Value simple_take(Value self, Value args) {
  if (zx_length(args)) {
    py_throw("TypeError", "get_nowait() takes no arguments");
  }
  Value data = zx_get(self, "$items");
  if (!zx_length(data)) {
    raise_queue_error("Empty");
  }
  return fifo_take(self, data);
}

static Value simple_put_nowait(Value self, Value args) {
  Value kw;
  size_t n = py_split_args(args, &kw);
  if (n == 1 && py_absent(kw)) {
    zxv_append(zx_get(self, "$items"), zx_get(args, 0));
  } else {
    size_t keys = py_absent(kw) ? 0 : (size_t)zx_length(zxv_keys(kw));
    simple_arguments(zx("put_nowait"), n, kw, keys);
    zxv_append(zx_get(self, "$items"), py_arg(args, n, 0, kw, "item", zx_null()));
  }
  return zx_null();
}

/* The bound and class-level forms share the same argument checks. A method
 * taken from the class must receive a SimpleQueue as its first argument. */
static Value simple_method(Value context, Value args) {
  Value self = zx_get(context, 0), name = zx_get(context, 1), kw;
  size_t n = py_split_args(args, &kw);
  if (py_absent(self)) {
    if (!n) {
      py_throw_val("TypeError", zx_join("unbound method SimpleQueue.", name,
                                        "() needs an argument"));
    }
    self = zx_get(args, 0);
    if (py_absent(self) || !zx_equal(zx_get(self, "$type"), simple_type)) {
      py_throw_val("TypeError",
                   zx_join("descriptor '", name,
                           "' for '_queue.SimpleQueue' objects doesn't apply to a '",
                           py_type_name(self), "' object"));
    }
    args = zx_method(args, "slice", 1);
    n--;
  }
  size_t keys = py_absent(kw) ? 0 : (size_t)zx_length(zxv_keys(kw));
  if (zx_equal(name, "empty") || zx_equal(name, "qsize")) {
    if (keys) {
      py_throw_val("TypeError",
                   zx_join("SimpleQueue.", name, "() takes no keyword arguments"));
    }
    if (n) {
      py_throw_val("TypeError", zx_join("SimpleQueue.", name, "() takes no arguments (",
                                        py_digits(n), " given)"));
    }
    return zx_equal(name, "empty") ? empty(self, args) : size(self, args);
  }
  if (zx_equal(name, "get_nowait")) {
    return simple_take(self, args);
  }
  simple_arguments(name, n, kw, keys);
  if (!zx_equal(name, "get")) {
    zxv_append(zx_get(self, "$items"), py_arg(args, n, 0, kw, "item", zx_null()));
    return zx_null();
  }
  Value block = py_arg(args, n, 0, kw, "block", zx_bool(1));
  Value timeout = py_arg(args, n, 1, kw, "timeout", zx_null());
  int waiting = py_truth(block);
  return dequeue(
      self, zx_list(zx_bool(waiting), waiting ? simple_timeout(timeout) : zx_null()));
}

static void bind_simple_methods(Value target, Value receiver) {
  for (size_t i = 0; i < sizeof simple_methods / sizeof simple_methods[0]; i++) {
    const char *name = simple_methods[i];
    if (!py_absent(receiver) && zx_equal(zx(name), "get_nowait")) {
      zx_set(target, name, zxv_bind(simple_take, receiver));
    } else if (!py_absent(receiver) && zx_equal(zx(name), "put_nowait")) {
      zx_set(target, name, zxv_bind(simple_put_nowait, receiver));
    } else {
      zx_set(target, name, zxv_bind(simple_method, zx_list(receiver, name)));
    }
  }
}

static Value create_queue(Value mode, Value args) {
  Value self = zx_props("$mode", mode, "$items", zx_array(), "$head", 0);
  if (zx_equal(mode, SIMPLE)) {
    if (zx_length(args)) {
      py_throw("TypeError", "SimpleQueue takes no arguments");
    }
    zx_set(self, "$type", simple_type);
    bind_simple_methods(self, self);
  } else {
    zx_set(self, "put", zxv_bind(enqueue, self));
    zx_set(self, "get", zxv_bind(dequeue, self));
    zx_set(self, "put_nowait", zxv_bind(put_nowait, self));
    zx_set(self, "get_nowait", zxv_bind(get_nowait, self));
    zx_set(self, "empty", zxv_bind(empty, self));
    zx_set(self, "qsize", zxv_bind(size, self));
    Value kw;
    size_t n = py_split_args(args, &kw);
    zx_set(self, "maxsize", py_arg(args, n, 0, kw, "maxsize", zx(0)));
    zx_set(self, "unfinished_tasks", 0);
    zx_set(self, "is_shutdown", zx_bool(0));
    zx_set(self, "full", zxv_bind(full, self));
    zx_set(self, "task_done", zxv_bind(task_done, self));
    zx_set(self, "join", zxv_bind(join_queue, self));
    zx_set(self, "shutdown", zxv_bind(shutdown_queue, self));
  }
  return self;
}

static Value exception(const char *name) {
  Value type = zxv_bind(construct_error, zx(name));
  zx_set(type, "kind", name);
  zx_set(type, "__name__", name);
  zx_set(type, "__module__", zx_equal(zx(name), "Empty") ? "_queue" : "queue");
  zx_set(errors, name, type);
  return type;
}

static void zx_module_init(void) {
  errors = zx_object();
  zxv_export("Empty", exception("Empty"));
  zxv_export("Full", exception("Full"));
  zxv_export("ShutDown", exception("ShutDown"));
  /* Preserve the callable signature when exporting the decorated type. */
  zxv_type_source("export declare function SimpleQueue(...args: any[]): any;\n");
  simple_type = zxv_bind(create_queue, zx(SIMPLE));
  zx_set(simple_type, "__name__", "SimpleQueue");
  zx_set(simple_type, "__module__", "_queue");
  bind_simple_methods(simple_type, zx_null());
  zxv_export("SimpleQueue", simple_type);
  zxv_export("Queue", zxv_bind(create_queue, zx(FIFO)));
  zxv_export("LifoQueue", zxv_bind(create_queue, zx(LIFO)));
  zxv_export("PriorityQueue", zxv_bind(create_queue, zx(PRIORITY)));
}
