#include <cmath>
#include <cstring>
#include <limits>
// clang-format off
#include <lua.hpp>
#include <lauxlib.h>
// clang-format on
#include <memory>
#include <new>

#define NDEBUG
#define __OPTIMIZE__ 1

// clang-format off
#include "simdjson.h"
#include "luasimdjson.h"
// clang-format on

#define LUA_SIMDJSON_NAME "simdjson"
#define LUA_SIMDJSON_VERSION "1.0.1"
#define LUA_SIMDJSON_VM_STATE_META "simdjson.decode_vm_state"
#define DEFAULT_MAX_DECODE_DEPTH static_cast<int>(simdjson::DEFAULT_MAX_DEPTH)
#define MAX_DECODE_DEPTH static_cast<int>(simdjson::DEFAULT_MAX_DEPTH)
#define DEFAULT_DECODE_BUFFER_SIZE (16 * 1024)
#define MAX_DECODE_BUFFER_SIZE (64 * 1024 * 1024)
#define DECODE_STACK_SLOTS_PER_TABLE 4

#if defined(_MSC_VER)
#define LUA_SIMDJSON_NOINLINE __declspec(noinline)
#else
#define LUA_SIMDJSON_NOINLINE __attribute__((noinline))
#endif

using namespace simdjson;

enum class decode_status {
  ok,
  lua_error,
  simdjson_error,
  unknown_json_type,
  depth_exceeded,
  stack_overflow,
  input_too_large,
  allocation_failed,
  object_in_use,
};

struct decode_outcome {
  decode_status status;
  simdjson::error_code error;
  int detail;
};

struct decode_context {
  int max_depth;
  int current_depth = 0;
  decode_status status = decode_status::ok;
  simdjson::error_code error = simdjson::SUCCESS;
  int detail = 0;
};

static bool fail_status(decode_context &context, decode_status status,
                        int detail = 0) {
  context.status = status;
  context.detail = detail;
  return false;
}

static bool fail_simdjson(decode_context &context, simdjson::error_code error) {
  context.status = decode_status::simdjson_error;
  context.error = error;
  return false;
}

static int raise_decode_error(lua_State *L, const decode_outcome &outcome) {
  switch (outcome.status) {
  case decode_status::ok:
    return 1;
  case decode_status::lua_error:
    return lua_error(L);
  case decode_status::simdjson_error:
    return luaL_error(L, "%s", simdjson::error_message(outcome.error));
  case decode_status::unknown_json_type:
    return luaL_error(L, "simdjson::ondemand::json_type::unknown or "
                         "unsupported type encountered");
  case decode_status::depth_exceeded:
    return luaL_error(L, "maximum nesting depth exceeded (limit: %d)",
                      outcome.detail);
  case decode_status::stack_overflow:
    return luaL_error(L, "cannot decode: Lua stack overflow");
  case decode_status::input_too_large:
    return luaL_error(L, "JSON input is too large");
  case decode_status::allocation_failed:
    return luaL_error(L, "failed to allocate JSON parse buffer");
  case decode_status::object_in_use:
    return luaL_error(L, "ParsedObject is already being traversed");
  }
  return luaL_error(L, "unknown decoder failure");
}

#if !defined(luaL_newlibtable) &&                                              \
    (!defined LUA_VERSION_NUM || LUA_VERSION_NUM <= 501)
/*
** set_funcs compat for 5.1
** Stolen from: http://lua-users.org/wiki/CompatibilityWithLuaFive
** Adapted from Lua 5.2.0
*/
static void luaL_setfuncs(lua_State *L, const luaL_Reg *l, int nup) {
  luaL_checkstack(L, nup + 1, "too many upvalues");
  for (; l->name != NULL; l++) { /* fill the table with given functions */
    int i;
    lua_pushstring(L, l->name);
    for (i = 0; i < nup; i++) /* copy upvalues to the top */
      lua_pushvalue(L, -(nup + 1));
    lua_pushcclosure(L, l->func, nup); /* closure with those upvalues */
    lua_settable(L, -(nup + 3));
  }
  lua_pop(L, nup); /* remove upvalues */
}
#endif

static int decode_vm_state_key_anchor = 0;

struct reusable_decode_state {
  ondemand::parser parser;
  std::unique_ptr<char[]> parse_buffer;
  size_t parse_buffer_capacity = 0;
  simdjson::padded_string file_parse_buffer;
  bool in_use = false;
};

struct decode_vm_state {
  reusable_decode_state state;
  int max_depth;
  size_t buffer_size;
  bool finalized;
};

static_assert(alignof(decode_vm_state) <= alignof(double) ||
                  alignof(decode_vm_state) <= alignof(void *),
              "decode_vm_state must fit Lua userdata alignment");

static int decode_vm_state_gc(lua_State *L) {
  auto *vm = reinterpret_cast<decode_vm_state *>(lua_touserdata(L, 1));
  if (vm != nullptr && !vm->finalized) {
    vm->finalized = true;
    vm->state.~reusable_decode_state();
  }
  return 0;
}

static void push_decode_vm_state(lua_State *L) {
  lua_pushlightuserdata(L, &decode_vm_state_key_anchor);
  lua_rawget(L, LUA_REGISTRYINDEX);
  if (lua_touserdata(L, -1) != nullptr) {
    return;
  }
  lua_pop(L, 1);

  auto *vm = reinterpret_cast<decode_vm_state *>(
      lua_newuserdata(L, sizeof(decode_vm_state)));
  vm->finalized = true;
  luaL_newmetatable(L, LUA_SIMDJSON_VM_STATE_META);
  lua_pushcfunction(L, decode_vm_state_gc);
  lua_setfield(L, -2, "__gc");
  lua_setmetatable(L, -2);

  new (&vm->state) reusable_decode_state();
  vm->max_depth = DEFAULT_MAX_DECODE_DEPTH;
  vm->buffer_size = DEFAULT_DECODE_BUFFER_SIZE;
  vm->finalized = false;

  lua_pushlightuserdata(L, &decode_vm_state_key_anchor);
  lua_pushvalue(L, -2);
  lua_rawset(L, LUA_REGISTRYINDEX);
}

static decode_vm_state *get_decode_vm_state(lua_State *L) {
  return reinterpret_cast<decode_vm_state *>(
      lua_touserdata(L, lua_upvalueindex(1)));
}

static void shrink_decode_buffers(reusable_decode_state &state,
                                  size_t desired_buffer_size) noexcept {
  state.file_parse_buffer = simdjson::padded_string();
  size_t max_retained = desired_buffer_size + SIMDJSON_PADDING;
  if (state.parse_buffer_capacity > max_retained) {
    state.parse_buffer.reset();
    state.parse_buffer_capacity = 0;
  }
  if (state.parser.capacity() > desired_buffer_size) {
    state.parser = ondemand::parser{};
  }
}

struct decode_state_lease {
  reusable_decode_state *state;
  std::unique_ptr<reusable_decode_state> fallback;
  size_t desired_buffer_size;
  bool using_vm_state;

  decode_state_lease(decode_vm_state *vm, size_t buffer_size) noexcept
      : state(nullptr), desired_buffer_size(buffer_size),
        using_vm_state(false) {
    if (vm != nullptr && !vm->finalized && !vm->state.in_use) {
      vm->state.in_use = true;
      state = &vm->state;
      using_vm_state = true;
      shrink_decode_buffers(*state, desired_buffer_size);
    } else {
      fallback.reset(new (std::nothrow) reusable_decode_state());
      state = fallback.get();
    }
  }

  ~decode_state_lease() {
    if (using_vm_state) {
      shrink_decode_buffers(*state, desired_buffer_size);
      state->in_use = false;
    }
  }
};

static simdjson::error_code
ensure_ondemand_parser_ready(ondemand::parser &parser, size_t doc_len,
                             size_t desired_buffer_size,
                             int max_depth) noexcept {
  size_t target_capacity =
      doc_len > desired_buffer_size ? doc_len : desired_buffer_size;
  size_t target_depth = static_cast<size_t>(max_depth);
  if (parser.capacity() < target_capacity ||
      parser.max_depth() < target_depth) {
    return parser.allocate(target_capacity, target_depth);
  }
  return simdjson::SUCCESS;
}

static int absolute_index(lua_State *L, int index) {
  if (index > 0 || index <= LUA_REGISTRYINDEX) {
    return index;
  }
  return lua_gettop(L) + index + 1;
}

static lua_Integer check_integer(lua_State *L, int index, const char *name,
                                 lua_Integer maximum) {
  if (lua_type(L, index) != LUA_TNUMBER) {
    luaL_error(L, "%s must be an integer", name);
  }

  lua_Number number = lua_tonumber(L, index);
  if (!std::isfinite(number) || std::floor(number) != number || number < 1 ||
      number > static_cast<lua_Number>(maximum)) {
    luaL_error(L, "%s must be an integer between 1 and %d", name,
               static_cast<int>(maximum));
  }
  return static_cast<lua_Integer>(number);
}

static int check_decode_depth(lua_State *L, int index, const char *name) {
  return static_cast<int>(check_integer(L, index, name, MAX_DECODE_DEPTH));
}

static size_t check_decode_buffer_size(lua_State *L, int index,
                                       const char *name) {
  return static_cast<size_t>(
      check_integer(L, index, name, MAX_DECODE_BUFFER_SIZE));
}

static bool is_known_decode_option(lua_State *L, int index) {
  size_t length = 0;
  const char *key = lua_tolstring(L, index, &length);
  return (length == sizeof("maxDepth") - 1 &&
          std::memcmp(key, "maxDepth", length) == 0) ||
         (length == sizeof("bufferSize") - 1 &&
          std::memcmp(key, "bufferSize", length) == 0);
}

static void validate_decode_options(lua_State *L, int table_index) {
  table_index = absolute_index(L, table_index);
  lua_pushnil(L);
  while (lua_next(L, table_index) != 0) {
    if (lua_type(L, -2) != LUA_TSTRING || !is_known_decode_option(L, -2)) {
      luaL_error(L, "unknown decode option");
    }
    lua_pop(L, 1);
  }
}

static void raw_get_field(lua_State *L, int table_index, const char *key) {
  lua_pushstring(L, key);
  lua_rawget(L, absolute_index(L, table_index));
}

static void parse_decode_options(lua_State *L, int table_index, int &max_depth,
                                 size_t &desired_buffer_size) {
  table_index = absolute_index(L, table_index);
  validate_decode_options(L, table_index);

  raw_get_field(L, table_index, "maxDepth");
  if (!lua_isnil(L, -1)) {
    max_depth = check_decode_depth(L, -1, "maxDepth");
  }
  lua_pop(L, 1);

  raw_get_field(L, table_index, "bufferSize");
  if (!lua_isnil(L, -1)) {
    desired_buffer_size = check_decode_buffer_size(L, -1, "bufferSize");
  }
  lua_pop(L, 1);
}

static int read_max_decode_depth(lua_State *L) {
  decode_vm_state *vm = get_decode_vm_state(L);
  return vm != nullptr ? vm->max_depth : DEFAULT_MAX_DECODE_DEPTH;
}

static size_t read_decode_buffer_size(lua_State *L) {
  decode_vm_state *vm = get_decode_vm_state(L);
  return vm != nullptr ? vm->buffer_size : DEFAULT_DECODE_BUFFER_SIZE;
}

#define DECODE_TRY(expr, out)                                                  \
  do {                                                                         \
    if (auto err_ = (expr).get(out); err_) {                                   \
      return fail_simdjson(context, err_);                                     \
    }                                                                          \
  } while (0)

template <typename T>
static LUA_SIMDJSON_NOINLINE bool
convert_ondemand_scalar_to_table(lua_State *L, T &element,
                                 ondemand::json_type type,
                                 decode_context &context) {
  switch (type) {
  case ondemand::json_type::number: {
    ondemand::number number;
    if (auto error = element.get_number().get(number); error) {
      if (error == simdjson::BIGINT_ERROR) {
        double value = 0;
        DECODE_TRY(element.get_double(), value);
        lua_pushnumber(L, value);
        return true;
      }
      return fail_simdjson(context, error);
    }

    switch (number.get_number_type()) {
    case SIMDJSON_BUILTIN_IMPLEMENTATION::number_type::floating_point_number:
      lua_pushnumber(L, number.get_double());
      break;

    case SIMDJSON_BUILTIN_IMPLEMENTATION::number_type::signed_integer: {
      int64_t value = number.get_int64();
#if defined(LUA_MAXINTEGER) && defined(LUA_MININTEGER)
      if (value < LUA_MININTEGER || value > LUA_MAXINTEGER) {
        lua_pushnumber(L, static_cast<lua_Number>(value));
      } else {
        lua_pushinteger(L, static_cast<lua_Integer>(value));
      }
#else
      lua_pushnumber(L, static_cast<lua_Number>(value));
#endif
      break;
    }

    case SIMDJSON_BUILTIN_IMPLEMENTATION::number_type::unsigned_integer: {
// a uint64 can be greater than an int64, so we must check how large and pass as
// a number if larger than LUA_MAXINTEGER (which is only defined in 5.3+)
#if defined(LUA_MAXINTEGER)
      uint64_t actual_value = number.get_uint64();
      if (actual_value > static_cast<uint64_t>(LUA_MAXINTEGER)) {
        lua_pushnumber(L, static_cast<lua_Number>(actual_value));
      } else {
        lua_pushinteger(L, static_cast<lua_Integer>(actual_value));
      }
#else
      lua_pushnumber(L, number.as_double());
#endif
      break;
    }

    case SIMDJSON_BUILTIN_IMPLEMENTATION::number_type::big_integer:
      lua_pushnumber(L, number.as_double());
      break;
    }
    return true;
  }

  case ondemand::json_type::string: {
    std::string_view s;
    DECODE_TRY(element.get_string(), s);
    lua_pushlstring(L, s.data(), s.size());
    return true;
  }

  case ondemand::json_type::boolean: {
    bool value = false;
    DECODE_TRY(element.get_bool(), value);
    lua_pushboolean(L, value);
    return true;
  }

  case ondemand::json_type::null: {
    bool is_null = false;
    DECODE_TRY(element.is_null(), is_null);
    if (!is_null) {
      return fail_simdjson(context, simdjson::INCORRECT_TYPE);
    }
    lua_pushlightuserdata(L, NULL);
    return true;
  }

  case ondemand::json_type::array:
  case ondemand::json_type::object:
  case ondemand::json_type::unknown:
  default:
    return fail_status(context, decode_status::unknown_json_type);
  }
}

static LUA_SIMDJSON_NOINLINE bool
push_object_field_key(lua_State *L,
                      simdjson_result<ondemand::field> &field_result,
                      ondemand::value &child, decode_context &context) {
  ondemand::field field;
  DECODE_TRY(std::move(field_result), field);
  std::string_view s;
  DECODE_TRY(field.unescaped_key(), s);
  lua_pushlstring(L, s.data(), s.size());
  child = std::move(field).value();
  return true;
}

template <typename T>
static LUA_SIMDJSON_NOINLINE bool
prepare_element_type(T &element, ondemand::json_type &type,
                     decode_context &context) {
  DECODE_TRY(element.type(), type);
  return true;
}

template <typename T>
static LUA_SIMDJSON_NOINLINE bool prepare_array(lua_State *L, T &element,
                                                ondemand::array &array,
                                                decode_context &context) {
  if (context.current_depth >= context.max_depth) {
    return fail_status(context, decode_status::depth_exceeded,
                       context.max_depth);
  }
  if (!lua_checkstack(L, DECODE_STACK_SLOTS_PER_TABLE)) {
    return fail_status(context, decode_status::stack_overflow);
  }
  DECODE_TRY(element.get_array(), array);
  context.current_depth++;
  lua_newtable(L);
  return true;
}

template <typename T>
static LUA_SIMDJSON_NOINLINE bool prepare_object(lua_State *L, T &element,
                                                 ondemand::object &object,
                                                 decode_context &context) {
  if (context.current_depth >= context.max_depth) {
    return fail_status(context, decode_status::depth_exceeded,
                       context.max_depth);
  }
  if (!lua_checkstack(L, DECODE_STACK_SLOTS_PER_TABLE)) {
    return fail_status(context, decode_status::stack_overflow);
  }
  DECODE_TRY(element.get_object(), object);
  context.current_depth++;
  lua_newtable(L);
  return true;
}

template <typename T>
static bool convert_ondemand_element_to_table(lua_State *L, T &element,
                                              decode_context &context) {
  static_assert(std::is_base_of<ondemand::document, T>::value ||
                    std::is_base_of<ondemand::value, T>::value,
                "type parameter must be document or value");

  ondemand::json_type type;
  if (!prepare_element_type(element, type, context)) {
    return false;
  }

  switch (type) {
  case ondemand::json_type::array: {
    ondemand::array array;
    if (!prepare_array(L, element, array, context)) {
      return false;
    }

    int count = 1;
    for (simdjson_result<ondemand::value> child_result : array) {
      ondemand::value child;
      DECODE_TRY(child_result, child);
      if (!convert_ondemand_element_to_table(L, child, context)) {
        return false;
      }
      lua_rawseti(L, -2, count++);
    }
    context.current_depth--;
    return true;
  }

  case ondemand::json_type::object: {
    ondemand::object object;
    if (!prepare_object(L, element, object, context)) {
      return false;
    }

    for (simdjson_result<ondemand::field> field_result : object) {
      ondemand::value child;
      if (!push_object_field_key(L, field_result, child, context)) {
        return false;
      }
      if (!convert_ondemand_element_to_table(L, child, context)) {
        return false;
      }
      lua_rawset(L, -3);
    }
    context.current_depth--;
    return true;
  }

  default:
    return convert_ondemand_scalar_to_table(L, element, type, context);
  }
}

#undef DECODE_TRY

static_assert(std::is_trivially_destructible<ondemand::document>::value &&
                  std::is_trivially_destructible<ondemand::value>::value &&
                  std::is_trivially_destructible<ondemand::array>::value &&
                  std::is_trivially_destructible<ondemand::object>::value &&
                  std::is_trivially_destructible<ondemand::field>::value &&
                  std::is_trivially_destructible<ondemand::number>::value,
              "ondemand types used inside lua_pcall must be trivially destructible");

struct convert_call_args {
  ondemand::document *doc;
  ondemand::value *val;
  decode_context *context;
};

static int convert_element_protected(lua_State *L) {
  auto *args = reinterpret_cast<convert_call_args *>(lua_touserdata(L, 1));
  bool ok =
      (args->doc != nullptr)
          ? convert_ondemand_element_to_table(L, *args->doc, *args->context)
          : convert_ondemand_element_to_table(L, *args->val, *args->context);
  return ok ? 1 : 0;
}

static decode_outcome run_protected_convert(lua_State *L, int convert_fn_index,
                                            ondemand::document *doc,
                                            ondemand::value *val,
                                            int max_depth) {
  if (!lua_checkstack(L, 2)) {
    return {decode_status::stack_overflow, simdjson::SUCCESS, 0};
  }
  const int initial_top = lua_gettop(L);
  decode_context context{max_depth};
  convert_call_args args{doc, val, &context};
  lua_pushvalue(L, convert_fn_index);
  lua_pushlightuserdata(L, &args);
  if (lua_pcall(L, 1, 1, 0) != 0) {
    return {decode_status::lua_error, simdjson::SUCCESS, 0};
  }
  if (context.status != decode_status::ok) {
    lua_settop(L, initial_top);
    return {context.status, context.error, context.detail};
  }
  if (doc != nullptr && !doc->at_end()) {
    lua_settop(L, initial_top);
    return {decode_status::simdjson_error, simdjson::TRAILING_CONTENT, 0};
  }
  return {decode_status::ok, simdjson::SUCCESS, 0};
}

static LUA_SIMDJSON_NOINLINE decode_outcome
parse_value(lua_State *L, decode_vm_state *vm_state, const char *json_str,
            size_t json_str_len, int max_depth, size_t desired_buffer_size) {
  decode_state_lease lease(vm_state, desired_buffer_size);
  if (lease.state == nullptr) {
    return {decode_status::allocation_failed, simdjson::SUCCESS, 0};
  }
  reusable_decode_state &state = *lease.state;

  if (json_str_len > std::numeric_limits<size_t>::max() - SIMDJSON_PADDING) {
    return {decode_status::input_too_large, simdjson::SUCCESS, 0};
  }

  size_t base_capacity =
      json_str_len > desired_buffer_size ? json_str_len : desired_buffer_size;
  size_t required_capacity = base_capacity + SIMDJSON_PADDING;
  if (state.parse_buffer_capacity < required_capacity) {
    state.parse_buffer.reset();
    state.parse_buffer_capacity = 0;
    char *replacement = new (std::nothrow) char[required_capacity];
    if (replacement == nullptr) {
      return {decode_status::allocation_failed, simdjson::SUCCESS, 0};
    }
    state.parse_buffer.reset(replacement);
    state.parse_buffer_capacity = required_capacity;
  }

  if (json_str_len > 0) {
    std::memcpy(state.parse_buffer.get(), json_str, json_str_len);
  }
  std::memset(state.parse_buffer.get() + json_str_len, 0, SIMDJSON_PADDING);
  simdjson::padded_string_view padded_view(
      state.parse_buffer.get(), json_str_len, state.parse_buffer_capacity);

  if (auto error = ensure_ondemand_parser_ready(state.parser, json_str_len,
                                                desired_buffer_size, max_depth);
      error) {
    return {decode_status::simdjson_error, error, 0};
  }

  ondemand::document doc;
  if (auto error = state.parser.iterate(padded_view).get(doc); error) {
    return {decode_status::simdjson_error, error, 0};
  }

  return run_protected_convert(L, lua_upvalueindex(2), &doc, nullptr,
                               max_depth);
}

static LUA_SIMDJSON_NOINLINE decode_outcome parse_file_value(
    lua_State *L, decode_vm_state *vm_state, const char *json_file,
    size_t json_file_len, int max_depth, size_t desired_buffer_size) {
  decode_state_lease lease(vm_state, desired_buffer_size);
  if (lease.state == nullptr) {
    return {decode_status::allocation_failed, simdjson::SUCCESS, 0};
  }
  reusable_decode_state &state = *lease.state;

  if (std::memchr(json_file, '\0', json_file_len) != nullptr) {
    return {decode_status::simdjson_error, simdjson::IO_ERROR, 0};
  }

  if (auto error =
          simdjson::padded_string::load(json_file).get(state.file_parse_buffer);
      error) {
    return {decode_status::simdjson_error, error, 0};
  }

  if (auto error = ensure_ondemand_parser_ready(state.parser,
                                                state.file_parse_buffer.size(),
                                                desired_buffer_size, max_depth);
      error) {
    return {decode_status::simdjson_error, error, 0};
  }

  ondemand::document doc;
  if (auto error = state.parser.iterate(state.file_parse_buffer).get(doc);
      error) {
    return {decode_status::simdjson_error, error, 0};
  }

  return run_protected_convert(L, lua_upvalueindex(2), &doc, nullptr,
                               max_depth);
}

static int parse(lua_State *L) {
  int argument_count = lua_gettop(L);
  luaL_argcheck(L, argument_count >= 1 && argument_count <= 2, 1,
                "expected 1 or 2 arguments");
  size_t json_str_len = 0;
  const char *json_str = luaL_checklstring(L, 1, &json_str_len);

  int max_depth = read_max_decode_depth(L);
  size_t desired_buffer_size = read_decode_buffer_size(L);
  if (argument_count == 2) {
    luaL_checktype(L, 2, LUA_TTABLE);
    parse_decode_options(L, 2, max_depth, desired_buffer_size);
  }

  decode_vm_state *vm_state = get_decode_vm_state(L);
  const int initial_top = lua_gettop(L);
  decode_outcome outcome = parse_value(L, vm_state, json_str, json_str_len,
                                       max_depth, desired_buffer_size);
  if (outcome.status != decode_status::ok) {
    if (outcome.status != decode_status::lua_error) {
      lua_settop(L, initial_top);
    }
    return raise_decode_error(L, outcome);
  }

  return 1;
}

static int parse_file(lua_State *L) {
  int argument_count = lua_gettop(L);
  luaL_argcheck(L, argument_count >= 1 && argument_count <= 2, 1,
                "expected 1 or 2 arguments");
  size_t json_file_len = 0;
  const char *json_file = luaL_checklstring(L, 1, &json_file_len);

  int max_depth = read_max_decode_depth(L);
  size_t desired_buffer_size = read_decode_buffer_size(L);
  if (argument_count == 2) {
    luaL_checktype(L, 2, LUA_TTABLE);
    parse_decode_options(L, 2, max_depth, desired_buffer_size);
  }

  decode_vm_state *vm_state = get_decode_vm_state(L);
  const int initial_top = lua_gettop(L);
  decode_outcome outcome = parse_file_value(
      L, vm_state, json_file, json_file_len, max_depth, desired_buffer_size);
  if (outcome.status != decode_status::ok) {
    if (outcome.status != decode_status::lua_error) {
      lua_settop(L, initial_top);
    }
    return raise_decode_error(L, outcome);
  }

  return 1;
}

static int set_max_decode_depth(lua_State *L) {
  int max_depth = check_decode_depth(L, 1, "maximum decode depth");
  if (decode_vm_state *vm = get_decode_vm_state(L); vm != nullptr) {
    vm->max_depth = max_depth;
  }
  return 0;
}

static int get_max_decode_depth(lua_State *L) {
  lua_pushinteger(L, read_max_decode_depth(L));
  return 1;
}

static int set_decode_buffer_size(lua_State *L) {
  size_t buffer_size = check_decode_buffer_size(L, 1, "decode buffer size");
  if (decode_vm_state *vm = get_decode_vm_state(L); vm != nullptr) {
    vm->buffer_size = buffer_size;
  }
  return 0;
}

static int get_decode_buffer_size(lua_State *L) {
  lua_pushinteger(L, static_cast<lua_Integer>(read_decode_buffer_size(L)));
  return 1;
}

static int debug_decode_capacities(lua_State *L) {
  decode_vm_state *vm = get_decode_vm_state(L);
  bool alive = (vm != nullptr && !vm->finalized);
  lua_newtable(L);
  lua_pushinteger(
      L, static_cast<lua_Integer>(alive ? vm->state.parse_buffer_capacity : 0));
  lua_setfield(L, -2, "parseBuffer");
  lua_pushinteger(L, static_cast<lua_Integer>(
                         alive ? vm->state.file_parse_buffer.size() : 0));
  lua_setfield(L, -2, "fileBuffer");
  lua_pushinteger(
      L, static_cast<lua_Integer>(alive ? vm->state.parser.capacity() : 0));
  lua_setfield(L, -2, "parserCapacity");
  lua_pushboolean(L, (alive && vm->state.in_use) ? 1 : 0);
  lua_setfield(L, -2, "inUse");
  return 1;
}

static LUA_SIMDJSON_NOINLINE bool
format_active_implementation(char *buffer, size_t buffer_size,
                             size_t &out_length) noexcept {
  out_length = 0;
  if (buffer == nullptr || buffer_size == 0) {
    return false;
  }
  try {
    const auto &implementation = simdjson::get_active_implementation();
    std::string name = implementation->name();
    std::string description = implementation->description();
    if (name.size() + description.size() + 3 >= buffer_size) {
      return false;
    }
    size_t pos = 0;
    std::memcpy(buffer + pos, name.data(), name.size());
    pos += name.size();
    buffer[pos++] = ' ';
    buffer[pos++] = '(';
    std::memcpy(buffer + pos, description.data(), description.size());
    pos += description.size();
    buffer[pos++] = ')';
    buffer[pos] = '\0';
    out_length = pos;
    return true;
  } catch (...) {
    buffer[0] = '\0';
    return false;
  }
}

static int active_implementation(lua_State *L) {
  char buffer[256];
  size_t length = 0;
  if (!format_active_implementation(buffer, sizeof(buffer), length)) {
    return luaL_error(L, "failed to retrieve active implementation");
  }
  lua_pushlstring(L, buffer, length);
  return 1;
}

// ParsedObject as C++ class
#define LUA_MYOBJECT "ParsedObject"

class ParsedObject {
private:
  simdjson::padded_string json_string;
  ondemand::document doc;
  std::unique_ptr<ondemand::parser> parser;

  ParsedObject() = default;

public:
  bool in_use = false;

  ~ParsedObject() = default;
  ondemand::document *get_doc() { return &(this->doc); }

  static LUA_SIMDJSON_NOINLINE decode_outcome create_from_string(
      const char *json_str, size_t json_str_len, ParsedObject **out) noexcept {
    *out = nullptr;
    if (json_str_len > std::numeric_limits<size_t>::max() - SIMDJSON_PADDING) {
      return {decode_status::input_too_large, simdjson::SUCCESS, 0};
    }

    std::unique_ptr<ParsedObject> obj(new (std::nothrow) ParsedObject());
    if (!obj) {
      return {decode_status::allocation_failed, simdjson::SUCCESS, 0};
    }

    obj->parser.reset(new (std::nothrow) ondemand::parser{});
    if (!obj->parser) {
      return {decode_status::allocation_failed, simdjson::SUCCESS, 0};
    }

    obj->json_string = simdjson::padded_string(json_str, json_str_len);
    if (obj->json_string.data() == nullptr) {
      return {decode_status::allocation_failed, simdjson::SUCCESS, 0};
    }

    if (auto error = obj->parser->iterate(obj->json_string).get(obj->doc);
        error) {
      return {decode_status::simdjson_error, error, 0};
    }

    *out = obj.release();
    return {decode_status::ok, simdjson::SUCCESS, 0};
  }

  static LUA_SIMDJSON_NOINLINE decode_outcome
  create_from_file(const char *json_file, size_t json_file_len,
                   ParsedObject **out) noexcept {
    *out = nullptr;
    if (std::memchr(json_file, '\0', json_file_len) != nullptr) {
      return {decode_status::simdjson_error, simdjson::IO_ERROR, 0};
    }

    std::unique_ptr<ParsedObject> obj(new (std::nothrow) ParsedObject());
    if (!obj) {
      return {decode_status::allocation_failed, simdjson::SUCCESS, 0};
    }

    obj->parser.reset(new (std::nothrow) ondemand::parser{});
    if (!obj->parser) {
      return {decode_status::allocation_failed, simdjson::SUCCESS, 0};
    }

    if (auto error =
            simdjson::padded_string::load(json_file).get(obj->json_string);
        error) {
      return {decode_status::simdjson_error, error, 0};
    }

    if (auto error = obj->parser->iterate(obj->json_string).get(obj->doc);
        error) {
      return {decode_status::simdjson_error, error, 0};
    }

    *out = obj.release();
    return {decode_status::ok, simdjson::SUCCESS, 0};
  }
};

static int ParsedObject_delete(lua_State *L) {
  ParsedObject **slot = reinterpret_cast<ParsedObject **>(lua_touserdata(L, 1));
  if (slot != nullptr && *slot != nullptr) {
    delete *slot;
    *slot = nullptr;
  }
  return 0;
}

static int ParsedObject_open(lua_State *L) {
  size_t json_str_len = 0;
  const char *json_str = luaL_checklstring(L, 1, &json_str_len);

  ParsedObject **slot = reinterpret_cast<ParsedObject **>(
      lua_newuserdata(L, sizeof(ParsedObject *)));
  *slot = nullptr;
  luaL_getmetatable(L, LUA_MYOBJECT);
  lua_setmetatable(L, -2);

  decode_outcome outcome =
      ParsedObject::create_from_string(json_str, json_str_len, slot);
  if (outcome.status != decode_status::ok) {
    return raise_decode_error(L, outcome);
  }
  return 1;
}

static int ParsedObject_open_file(lua_State *L) {
  size_t json_file_len = 0;
  const char *json_file = luaL_checklstring(L, 1, &json_file_len);

  ParsedObject **slot = reinterpret_cast<ParsedObject **>(
      lua_newuserdata(L, sizeof(ParsedObject *)));
  *slot = nullptr;
  luaL_getmetatable(L, LUA_MYOBJECT);
  lua_setmetatable(L, -2);

  decode_outcome outcome =
      ParsedObject::create_from_file(json_file, json_file_len, slot);
  if (outcome.status != decode_status::ok) {
    return raise_decode_error(L, outcome);
  }
  return 1;
}

struct in_use_guard {
  bool &flag;
  explicit in_use_guard(bool &target) noexcept : flag(target) { flag = true; }
  ~in_use_guard() { flag = false; }
};

static LUA_SIMDJSON_NOINLINE decode_outcome
at_pointer_value(lua_State *L, ParsedObject *object_holder, const char *pointer,
                 size_t pointer_len, int max_depth) {
  if (object_holder->in_use) {
    return {decode_status::object_in_use, simdjson::SUCCESS, 0};
  }
  in_use_guard guard(object_holder->in_use);

  ondemand::document *document = object_holder->get_doc();
  if (pointer_len == 0) {
    if (!document->is_alive()) {
      return {decode_status::simdjson_error, simdjson::UNINITIALIZED, 0};
    }
    document->rewind();
    return run_protected_convert(L, lua_upvalueindex(2), document, nullptr,
                                 max_depth);
  }

  ondemand::value returned_element;
  if (auto error = document->at_pointer(std::string_view(pointer, pointer_len))
                       .get(returned_element);
      error) {
    return {decode_status::simdjson_error, error, 0};
  }
  return run_protected_convert(L, lua_upvalueindex(2), nullptr,
                               &returned_element, max_depth);
}

static int ParsedObject_atPointer(lua_State *L) {
  int argument_count = lua_gettop(L);
  luaL_argcheck(L, argument_count >= 2 && argument_count <= 3, 2,
                "expected 2 or 3 arguments");
  ParsedObject **slot =
      reinterpret_cast<ParsedObject **>(luaL_checkudata(L, 1, LUA_MYOBJECT));
  if (slot == nullptr || *slot == nullptr) {
    return luaL_error(L, "invalid ParsedObject");
  }
  ParsedObject *object_holder = *slot;
  size_t pointer_len = 0;
  const char *pointer = (lua_type(L, 2) == LUA_TSTRING)
                            ? lua_tolstring(L, 2, &pointer_len)
                            : luaL_checklstring(L, 2, &pointer_len);

  int max_depth = read_max_decode_depth(L);
  size_t desired_buffer_size = read_decode_buffer_size(L);
  if (argument_count == 3) {
    luaL_checktype(L, 3, LUA_TTABLE);
    parse_decode_options(L, 3, max_depth, desired_buffer_size);
  }
  (void)desired_buffer_size;

  const int initial_top = lua_gettop(L);
  decode_outcome outcome =
      at_pointer_value(L, object_holder, pointer, pointer_len, max_depth);
  if (outcome.status != decode_status::ok) {
    if (outcome.status != decode_status::lua_error) {
      lua_settop(L, initial_top);
    }
    return raise_decode_error(L, outcome);
  }

  return 1;
}

static int ParsedObject_newindex(lua_State *L) {
  luaL_error(
      L,
      "This should be treated as a read-only table. We may one day add array "
      "access for the elements, and it'll likely not be modifiable.");
  return 1;
}

static const struct luaL_Reg arraylib_m[] = {
    {"atPointer", ParsedObject_atPointer},
    {"__newindex", ParsedObject_newindex},
    {"__gc", ParsedObject_delete},
    {NULL, NULL}};

int luaopen_simdjson(lua_State *L) {
  luaL_newmetatable(L, LUA_MYOBJECT);
  lua_pushvalue(L, -1); /* duplicates the metatable */
  lua_setfield(L, -2, "__index");
  push_decode_vm_state(L);
  lua_pushcfunction(L, convert_element_protected);
  luaL_setfuncs(L, arraylib_m, 2);
  lua_pop(L, 1);

  lua_newtable(L);
  push_decode_vm_state(L);
  lua_pushcfunction(L, convert_element_protected);
  luaL_setfuncs(L, luasimdjson, 2);

  lua_pushlightuserdata(L, NULL);
  lua_setfield(L, -2, "null");

  lua_pushliteral(L, LUA_SIMDJSON_NAME);
  lua_setfield(L, -2, "_NAME");
  lua_pushliteral(L, LUA_SIMDJSON_VERSION);
  lua_setfield(L, -2, "_VERSION");

  return 1;
}
