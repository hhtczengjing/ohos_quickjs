/*
 * Copyright (c) 2021 Huawei Device Co., Ltd.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "napi/native_api.h"
#include "quickjs_headers.h"
#include "handle_registry.h"
#include <string>
#include <vector>
#include <cstring>

// Static member definitions for registries
std::mutex EngineRegistry::mutex_;
std::unordered_map<int64_t, EngineEntry> EngineRegistry::engines_;
int64_t EngineRegistry::nextHandle_ = 1;

std::mutex ValueRegistry::mutex_;
std::unordered_map<int64_t, ValueEntry> ValueRegistry::values_;
int64_t ValueRegistry::nextHandle_ = 1;

#define NAPI_CALL_RET(call, return_value)                                                                              \
    do {                                                                                                               \
        napi_status status = (call);                                                                                   \
        if (status != napi_ok) {                                                                                       \
            const napi_extended_error_info *error_info = nullptr;                                                      \
            napi_get_last_error_info(env, &error_info);                                                                \
            bool is_pending;                                                                                           \
            napi_is_exception_pending(env, &is_pending);                                                               \
            if (!is_pending) {                                                                                         \
                auto message = error_info->error_message ? error_info->error_message : "null";                         \
                napi_throw_error(env, nullptr, message);                                                               \
                return return_value;                                                                                   \
            }                                                                                                          \
        }                                                                                                              \
    } while (0)

#define NAPI_CALL(call) NAPI_CALL_RET(call, nullptr)

// Helper: convert JSValue to int64_t handle via ValueRegistry
static napi_value JSValueToHandle(napi_env env, JSValue value, JSContext* ctx) {
    JSValue dup = JS_DupValue(ctx, value);
    int64_t handle = ValueRegistry::Register(dup, ctx);
    napi_value result;
    napi_create_bigint_uint64(env, (uint64_t)handle, &result);
    return result;
}

// Helper: get JSValue from handle
static ValueEntry HandleToValue(int64_t handle) {
    return ValueRegistry::Get(handle);
}

// Helper: get context from engine handle
static JSContext* HandleToContext(int64_t handle) {
    return EngineRegistry::GetContext(handle);
}

// Helper: read bigint arg
static int64_t NValueToHandle(napi_env env, napi_value value) {
    uint64_t result;
    bool lossless;
    napi_get_value_bigint_uint64(env, value, &result, &lossless);
    return (int64_t)result;
}

// Helper: read string arg (may be undefined/null)
static std::string NValueToString(napi_env env, napi_value value);

// Helper: convert NAPI value to QuickJS JSValue.
// A bigint argument is a registered JSValue handle: look it up and dup the
// value because JS_SetPropertyStr/JS_SetPropertyUint32 consume the reference.
static JSValue NAPIValueToJSValue(napi_env env, napi_value value, JSContext* ctx) {
    napi_valuetype type;
    napi_typeof(env, value, &type);

    if (type == napi_number) {
        double num;
        napi_get_value_double(env, value, &num);
        return JS_NewFloat64(ctx, num);
    } else if (type == napi_string) {
        std::string str = NValueToString(env, value);
        return JS_NewStringLen(ctx, str.data(), str.size());
    } else if (type == napi_boolean) {
        bool b;
        napi_get_value_bool(env, value, &b);
        return JS_NewBool(ctx, b);
    } else if (type == napi_bigint) {
        int64_t handle = NValueToHandle(env, value);
        ValueEntry entry = HandleToValue(handle);
        if (entry.context == ctx) {
            return JS_DupValue(ctx, entry.value);
        }
        return JS_NewInt64(ctx, handle);
    } else if (type == napi_null) {
        return JS_NULL;
    } else {
        return JS_UNDEFINED;
    }
}

// Helper: free JSValue args after call
static void FreeJSValues(JSContext* ctx, std::vector<JSValue>& values) {
    for (auto& v : values) {
        JS_FreeValue(ctx, v);
    }
}

// Helper: read string arg (may be undefined)
static std::string NValueToString(napi_env env, napi_value value) {
    napi_valuetype type;
    napi_typeof(env, value, &type);
    if (type == napi_undefined || type == napi_null) {
        return "";
    }
    size_t size = 0;
    napi_get_value_string_utf8(env, value, nullptr, 0, &size);
    // NUL bytes inside the string must be preserved, so keep the explicit
    // length returned by N-API instead of relying on a terminating '\0'.
    std::string result(size + 1, '\0');
    size_t copied = 0;
    napi_get_value_string_utf8(env, value, &result[0], result.size(), &copied);
    result.resize(copied);
    return result;
}

static napi_value NAPIUndefined(napi_env env) {
    napi_value result = nullptr;
    napi_get_undefined(env, &result);
    return result;
}

static napi_value NAPIBoolean(napi_env env, bool value) {
    napi_value result;
    napi_get_boolean(env, value, &result);
    return result;
}

static napi_value NAPINumber(napi_env env, double value) {
    napi_value result;
    napi_create_double(env, value, &result);
    return result;
}

// ============== Engine/Context Lifecycle ==============

static napi_value CreateEngine(napi_env env, napi_callback_info info) {
    JSRuntime* rt = JS_NewRuntime();
    JS_SetMemoryLimit(rt, 64 * 1024 * 1024);  // 64MB memory limit
    JS_SetMaxStackSize(rt, 256 * 1024);       // 256KB stack limit
    JSContext* ctx = JS_NewContext(rt);
    if (!ctx) {
        return NAPIUndefined(env);
    }
    int64_t handle = EngineRegistry::Register(rt, ctx);
    napi_value result;
    napi_create_bigint_uint64(env, (uint64_t)handle, &result);
    return result;
}

static napi_value ReleaseEngine(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (ctx) {
        JSRuntime* rt = EngineRegistry::GetRuntime(engineHandle);
        EngineRegistry::Unregister(engineHandle);
        JS_FreeContext(ctx);
        JS_FreeRuntime(rt);
    }
    return NAPIUndefined(env);
}

static napi_value GetGlobal(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) {
        return NAPIUndefined(env);
    }

    JSValue globalVal = JS_GetGlobalObject(ctx);
    return JSValueToHandle(env, globalVal, ctx);
}

// ============== Value Factory ==============

static napi_value CreateUndefined(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) return NAPIUndefined(env);

    return JSValueToHandle(env, JS_UNDEFINED, ctx);
}

static napi_value CreateNull(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) return NAPIUndefined(env);

    return JSValueToHandle(env, JS_NULL, ctx);
}

static napi_value CreateBoolean(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) return NAPIUndefined(env);

    bool value;
    napi_get_value_bool(env, args[1], &value);
    return JSValueToHandle(env, JS_NewBool(ctx, value), ctx);
}

static napi_value CreateNumber(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) return NAPIUndefined(env);

    double value;
    napi_get_value_double(env, args[1], &value);
    return JSValueToHandle(env, JS_NewFloat64(ctx, value), ctx);
}

static napi_value CreateString(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) return NAPIUndefined(env);

    std::string str = NValueToString(env, args[1]);
    return JSValueToHandle(env, JS_NewStringLen(ctx, str.data(), str.size()), ctx);
}

static napi_value CreateObject(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) return NAPIUndefined(env);

    return JSValueToHandle(env, JS_NewObject(ctx), ctx);
}

static napi_value CreateArray(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) return NAPIUndefined(env);

    JSValue arr = JS_NewArray(ctx);
    if (argc > 1) {
        napi_valuetype type;
        napi_typeof(env, args[1], &type);
        if (type == napi_number) {
            double len;
            napi_get_value_double(env, args[1], &len);
            JS_SetPropertyStr(ctx, arr, "length", JS_NewInt64(ctx, (int64_t)len));
        }
    }
    return JSValueToHandle(env, arr, ctx);
}

static napi_value CreateError(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) return NAPIUndefined(env);

    std::string code = NValueToString(env, args[1]);
    std::string message = NValueToString(env, args[2]);

    std::string name = code.empty() ? "Error" : code;
    JSValue error = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, error, "message", JS_NewStringLen(ctx, message.data(), message.size()));
    JS_SetPropertyStr(ctx, error, "name", JS_NewStringLen(ctx, name.data(), name.size()));
    return JSValueToHandle(env, error, ctx);
}

static napi_value CreateDate(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) return NAPIUndefined(env);

    double timeMs;
    napi_get_value_double(env, args[1], &timeMs);
    JSValue dateVal = JS_StrictDate(ctx, timeMs);
    return JSValueToHandle(env, dateVal, ctx);
}

// ============== Value Type Checks ==============

static napi_value IsUndefined(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t valueHandle = NValueToHandle(env, args[0]);
    ValueEntry entry = HandleToValue(valueHandle);
    if (!entry.context) return NAPIBoolean(env, false);

    return NAPIBoolean(env, JS_IsUndefined(entry.value));
}

static napi_value IsNull(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t valueHandle = NValueToHandle(env, args[0]);
    ValueEntry entry = HandleToValue(valueHandle);
    if (!entry.context) return NAPIBoolean(env, false);

    return NAPIBoolean(env, JS_IsNull(entry.value));
}

static napi_value IsBoolean(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t valueHandle = NValueToHandle(env, args[0]);
    ValueEntry entry = HandleToValue(valueHandle);
    if (!entry.context) return NAPIBoolean(env, false);

    return NAPIBoolean(env, JS_IsBool(entry.value));
}

static napi_value IsNumber(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t valueHandle = NValueToHandle(env, args[0]);
    ValueEntry entry = HandleToValue(valueHandle);
    if (!entry.context) return NAPIBoolean(env, false);

    return NAPIBoolean(env, JS_IsNumber(entry.value));
}

static napi_value IsString(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t valueHandle = NValueToHandle(env, args[0]);
    ValueEntry entry = HandleToValue(valueHandle);
    if (!entry.context) return NAPIBoolean(env, false);

    return NAPIBoolean(env, JS_IsString(entry.value));
}

static napi_value IsObject(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t valueHandle = NValueToHandle(env, args[0]);
    ValueEntry entry = HandleToValue(valueHandle);
    if (!entry.context) return NAPIBoolean(env, false);

    return NAPIBoolean(env, JS_IsObject(entry.value));
}

static napi_value IsArray(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t valueHandle = NValueToHandle(env, args[0]);
    ValueEntry entry = HandleToValue(valueHandle);
    if (!entry.context) return NAPIBoolean(env, false);

    return NAPIBoolean(env, JS_IsArray(entry.context, entry.value));
}

static napi_value IsDate(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t valueHandle = NValueToHandle(env, args[0]);
    ValueEntry entry = HandleToValue(valueHandle);
    if (!entry.context) return NAPIBoolean(env, false);

    return NAPIBoolean(env, JS_IsDate(entry.context, entry.value));
}

static napi_value IsCallable(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t valueHandle = NValueToHandle(env, args[0]);
    ValueEntry entry = HandleToValue(valueHandle);
    if (!entry.context) return NAPIBoolean(env, false);

    return NAPIBoolean(env, JS_IsFunction(entry.context, entry.value));
}

static napi_value IsError(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t valueHandle = NValueToHandle(env, args[0]);
    ValueEntry entry = HandleToValue(valueHandle);
    if (!entry.context) return NAPIBoolean(env, false);

    return NAPIBoolean(env, JS_IsError(entry.context, entry.value));
}

// ============== Error / Exception ==============

static napi_value IsException(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t valueHandle = NValueToHandle(env, args[0]);
    ValueEntry entry = HandleToValue(valueHandle);
    if (!entry.context) return NAPIBoolean(env, false);

    return NAPIBoolean(env, JS_IsException(entry.value));
}

static napi_value GetException(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) {
        napi_value result;
        napi_create_bigint_uint64(env, 0, &result);
        return result;
    }

    // In QuickJS, we always try to get the exception value
    JSValue exc = JS_GetException(ctx);
    if (JS_IsUndefined(exc) || JS_IsNull(exc)) {
        napi_value result;
        napi_create_bigint_uint64(env, 0, &result);
        return result;
    }
    return JSValueToHandle(env, exc, ctx);
}

static napi_value ThrowException(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) {
        napi_value result;
        napi_create_bigint_uint64(env, 0, &result);
        return result;
    }

    int64_t valueHandle = NValueToHandle(env, args[1]);
    ValueEntry entry = HandleToValue(valueHandle);
    if (!entry.context) {
        napi_value result;
        napi_create_bigint_uint64(env, 0, &result);
        return result;
    }

    JSValue exc = JS_Throw(ctx, JS_DupValue(ctx, entry.value));
    return JSValueToHandle(env, exc, ctx);
}

// ============== Value Conversion ==============

static napi_value ToBooleanValue(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t valueHandle = NValueToHandle(env, args[0]);
    ValueEntry entry = HandleToValue(valueHandle);
    if (!entry.context) return NAPIBoolean(env, false);

    int result = JS_ToBool(entry.context, entry.value);
    return NAPIBoolean(env, result == 1);
}

static napi_value ToNumberValue(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t valueHandle = NValueToHandle(env, args[0]);
    ValueEntry entry = HandleToValue(valueHandle);
    if (!entry.context) return NAPINumber(env, 0);

    double result;
    JS_ToFloat64(entry.context, &result, entry.value);
    return NAPINumber(env, result);
}

static napi_value ToStringValue(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t valueHandle = NValueToHandle(env, args[0]);
    ValueEntry entry = HandleToValue(valueHandle);
    if (!entry.context) {
        napi_value result;
        napi_create_string_utf8(env, "", 0, &result);
        return result;
    }

    size_t len = 0;
    const char* str = JS_ToCStringLen(entry.context, &len, entry.value);
    napi_value result;
    if (str) {
        // Pass the explicit length so embedded NUL bytes survive the trip
        // back to ArkTS.
        napi_create_string_utf8(env, str, len, &result);
        JS_FreeCString(entry.context, str);
    } else {
        napi_create_string_utf8(env, "", 0, &result);
    }
    return result;
}

// ============== Property Access ==============

static napi_value GetProperty(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    int64_t objHandle = NValueToHandle(env, args[1]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) return NAPIUndefined(env);

    ValueEntry objEntry = HandleToValue(objHandle);
    if (!objEntry.context) return NAPIUndefined(env);

    std::string key = NValueToString(env, args[2]);
    JSValue prop = JS_GetPropertyStr(ctx, objEntry.value, key.c_str());
    return JSValueToHandle(env, prop, ctx);
}

static napi_value SetProperty(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value args[4] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    int64_t objHandle = NValueToHandle(env, args[1]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) return NAPIBoolean(env, false);

    ValueEntry objEntry = HandleToValue(objHandle);
    if (!objEntry.context) return NAPIBoolean(env, false);

    std::string key = NValueToString(env, args[2]);
    JSValue val = NAPIValueToJSValue(env, args[3], ctx);

    int result = JS_SetPropertyStr(ctx, objEntry.value, key.c_str(), val);
    return NAPIBoolean(env, result == 1);
}

static napi_value HasProperty(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    int64_t objHandle = NValueToHandle(env, args[1]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) return NAPIBoolean(env, false);

    ValueEntry objEntry = HandleToValue(objHandle);
    if (!objEntry.context) return NAPIBoolean(env, false);

    std::string key = NValueToString(env, args[2]);
    JSValue prop = JS_GetPropertyStr(ctx, objEntry.value, key.c_str());
    bool has = !JS_IsUndefined(prop);
    JS_FreeValue(ctx, prop);
    return NAPIBoolean(env, has);
}

static napi_value DeleteProperty(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    int64_t objHandle = NValueToHandle(env, args[1]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) return NAPIBoolean(env, false);

    ValueEntry objEntry = HandleToValue(objHandle);
    if (!objEntry.context) return NAPIBoolean(env, false);

    std::string key = NValueToString(env, args[2]);
    JSAtom atom = JS_NewAtom(ctx, key.c_str());
    int result = JS_DeleteProperty(ctx, objEntry.value, atom, 0);
    JS_FreeAtom(ctx, atom);
    return NAPIBoolean(env, result == 1);
}

static napi_value GetPropertyNames(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    int64_t objHandle = NValueToHandle(env, args[1]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) return NAPIUndefined(env);

    ValueEntry objEntry = HandleToValue(objHandle);
    if (!objEntry.context) return NAPIUndefined(env);

    JSPropertyEnum* props = nullptr;
    uint32_t count;
    if (JS_GetOwnPropertyNames(ctx, &props, &count, objEntry.value, JS_GPN_STRING_MASK) < 0) {
        return NAPIUndefined(env);
    }

    JSValue arr = JS_NewArray(ctx);
    for (uint32_t i = 0; i < count; i++) {
        const char* name = JS_AtomToCString(ctx, props[i].atom);
        if (name) {
            JS_SetPropertyUint32(ctx, arr, i, JS_NewString(ctx, name));
            JS_FreeCString(ctx, name);
        }
        JS_FreeAtom(ctx, props[i].atom);
    }
    js_free(ctx, props);
    return JSValueToHandle(env, arr, ctx);
}

static napi_value GetElement(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    int64_t arrayHandle = NValueToHandle(env, args[1]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) return NAPIUndefined(env);

    ValueEntry arrEntry = HandleToValue(arrayHandle);
    if (!arrEntry.context) return NAPIUndefined(env);

    double index;
    napi_get_value_double(env, args[2], &index);

    JSValue elem = JS_GetPropertyUint32(ctx, arrEntry.value, (uint32_t)index);
    return JSValueToHandle(env, elem, ctx);
}

static napi_value SetElement(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value args[4] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    int64_t arrayHandle = NValueToHandle(env, args[1]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) return NAPIBoolean(env, false);

    ValueEntry arrEntry = HandleToValue(arrayHandle);
    if (!arrEntry.context) return NAPIBoolean(env, false);

    double index;
    napi_get_value_double(env, args[2], &index);
    JSValue val = NAPIValueToJSValue(env, args[3], ctx);

    int result = JS_SetPropertyUint32(ctx, arrEntry.value, (uint32_t)index, val);
    return NAPIBoolean(env, result == 1);
}

static napi_value GetArrayLength(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    int64_t arrayHandle = NValueToHandle(env, args[1]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) return NAPINumber(env, 0);

    ValueEntry arrEntry = HandleToValue(arrayHandle);
    if (!arrEntry.context) return NAPINumber(env, 0);

    JSValue lenVal = JS_GetPropertyStr(ctx, arrEntry.value, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, lenVal);
    JS_FreeValue(ctx, lenVal);
    return NAPINumber(env, (double)len);
}

// ============== Function Call ==============

static napi_value CallFunction(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value args[4] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    int64_t thisHandle = NValueToHandle(env, args[1]);
    int64_t funcHandle = NValueToHandle(env, args[2]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) return NAPIUndefined(env);

    ValueEntry thisEntry = HandleToValue(thisHandle);
    ValueEntry funcEntry = HandleToValue(funcHandle);
    if (!funcEntry.context) return NAPIUndefined(env);

    uint32_t argsLen;
    napi_get_array_length(env, args[3], &argsLen);

    std::vector<JSValue> argValues(argsLen);
    for (uint32_t i = 0; i < argsLen; i++) {
        napi_value elem;
        napi_get_element(env, args[3], i, &elem);
        int64_t argHandle = NValueToHandle(env, elem);
        ValueEntry argEntry = HandleToValue(argHandle);
        argValues[i] = JS_DupValue(ctx, argEntry.context ? argEntry.value : JS_UNDEFINED);
    }

    JSValue thisVal = thisEntry.context ? thisEntry.value : JS_UNDEFINED;
    JSValue result = JS_Call(ctx, funcEntry.value, thisVal, argValues.size(),
                             (JSValueConst*)argValues.data());

    FreeJSValues(ctx, argValues);
    return JSValueToHandle(env, result, ctx);
}

static napi_value Construct(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    int64_t constructorHandle = NValueToHandle(env, args[1]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) return NAPIUndefined(env);

    ValueEntry ctorEntry = HandleToValue(constructorHandle);
    if (!ctorEntry.context) return NAPIUndefined(env);

    uint32_t argsLen;
    napi_get_array_length(env, args[2], &argsLen);

    std::vector<JSValue> argValues(argsLen);
    for (uint32_t i = 0; i < argsLen; i++) {
        napi_value elem;
        napi_get_element(env, args[2], i, &elem);
        int64_t argHandle = NValueToHandle(env, elem);
        ValueEntry argEntry = HandleToValue(argHandle);
        argValues[i] = JS_DupValue(ctx, argEntry.context ? argEntry.value : JS_UNDEFINED);
    }

    JSValue result = JS_CallConstructor(ctx, ctorEntry.value, argValues.size(),
                                        (JSValueConst*)argValues.data());

    FreeJSValues(ctx, argValues);
    return JSValueToHandle(env, result, ctx);
}

// ============== Comparison ==============

static napi_value StrictEquals(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t handle1 = NValueToHandle(env, args[0]);
    int64_t handle2 = NValueToHandle(env, args[1]);
    ValueEntry entry1 = HandleToValue(handle1);
    ValueEntry entry2 = HandleToValue(handle2);
    if (!entry1.context || !entry2.context) return NAPIBoolean(env, false);

    return NAPIBoolean(env, JS_StrictEquals(entry1.context, entry1.value, entry2.value));
}

static napi_value LooseEquals(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t handle1 = NValueToHandle(env, args[0]);
    int64_t handle2 = NValueToHandle(env, args[1]);
    ValueEntry entry1 = HandleToValue(handle1);
    ValueEntry entry2 = HandleToValue(handle2);
    if (!entry1.context || !entry2.context) return NAPIBoolean(env, false);

    return NAPIBoolean(env, JS_LooseEquals(entry1.context, entry1.value, entry2.value));
}

static napi_value InstanceOf(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t valueHandle = NValueToHandle(env, args[0]);
    int64_t constructorHandle = NValueToHandle(env, args[1]);
    ValueEntry valueEntry = HandleToValue(valueHandle);
    ValueEntry ctorEntry = HandleToValue(constructorHandle);
    if (!valueEntry.context || !ctorEntry.context) return NAPIBoolean(env, false);

    int result = JS_IsInstanceOf(valueEntry.context, valueEntry.value, ctorEntry.value);
    return NAPIBoolean(env, result == 1);
}

// ============== Value Lifecycle ==============

static napi_value AddRef(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t valueHandle = NValueToHandle(env, args[0]);
    ValueEntry entry = HandleToValue(valueHandle);
    if (entry.context) {
        JS_DupValue(entry.context, entry.value);
    }
    return NAPIUndefined(env);
}

static napi_value Release(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t valueHandle = NValueToHandle(env, args[0]);
    ValueEntry entry = HandleToValue(valueHandle);
    if (entry.context) {
        JS_FreeValue(entry.context, entry.value);
        ValueRegistry::Unregister(valueHandle);
    }
    return NAPIUndefined(env);
}

// ============== Evaluate Script ==============

static napi_value EvaluateScript(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {nullptr};
    NAPI_CALL(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr));

    int64_t engineHandle = NValueToHandle(env, args[0]);
    JSContext* ctx = HandleToContext(engineHandle);
    if (!ctx) return NAPIUndefined(env);

    std::string script = NValueToString(env, args[1]);
    std::string sourceURL;
    if (argc > 2) {
        sourceURL = NValueToString(env, args[2]);
    } else {
        sourceURL = "evaluate";
    }

    JSValue result = JS_Eval(ctx, script.c_str(), script.size(), sourceURL.c_str(), 0);
    return JSValueToHandle(env, result, ctx);
}

// ============== NAPI Init ==============

EXTERN_C_START
static napi_value Init(napi_env env, napi_value exports)
{
    napi_property_descriptor desc[] = {
        // Engine lifecycle
        { "createEngine", nullptr, CreateEngine, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "releaseEngine", nullptr, ReleaseEngine, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getGlobal", nullptr, GetGlobal, nullptr, nullptr, nullptr, napi_default, nullptr },

        // Value factory
        { "createUndefined", nullptr, CreateUndefined, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "createNull", nullptr, CreateNull, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "createBoolean", nullptr, CreateBoolean, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "createNumber", nullptr, CreateNumber, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "createString", nullptr, CreateString, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "createObject", nullptr, CreateObject, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "createArray", nullptr, CreateArray, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "createError", nullptr, CreateError, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "createDate", nullptr, CreateDate, nullptr, nullptr, nullptr, napi_default, nullptr },

        // Type checks
        { "isUndefined", nullptr, IsUndefined, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "isNull", nullptr, IsNull, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "isBoolean", nullptr, IsBoolean, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "isNumber", nullptr, IsNumber, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "isString", nullptr, IsString, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "isObject", nullptr, IsObject, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "isArray", nullptr, IsArray, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "isDate", nullptr, IsDate, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "isCallable", nullptr, IsCallable, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "isError", nullptr, IsError, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "isException", nullptr, IsException, nullptr, nullptr, nullptr, napi_default, nullptr },

        // Value conversion
        { "toBooleanValue", nullptr, ToBooleanValue, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "toNumberValue", nullptr, ToNumberValue, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "toStringValue", nullptr, ToStringValue, nullptr, nullptr, nullptr, napi_default, nullptr },

        // Property access
        { "getProperty", nullptr, GetProperty, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setProperty", nullptr, SetProperty, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "hasProperty", nullptr, HasProperty, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "deleteProperty", nullptr, DeleteProperty, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getPropertyNames", nullptr, GetPropertyNames, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getElement", nullptr, GetElement, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setElement", nullptr, SetElement, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getArrayLength", nullptr, GetArrayLength, nullptr, nullptr, nullptr, napi_default, nullptr },

        // Function call
        { "callFunction", nullptr, CallFunction, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "construct", nullptr, Construct, nullptr, nullptr, nullptr, napi_default, nullptr },

        // Comparison
        { "strictEquals", nullptr, StrictEquals, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "looseEquals", nullptr, LooseEquals, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "instanceOf", nullptr, InstanceOf, nullptr, nullptr, nullptr, napi_default, nullptr },

        // Value lifecycle
        { "addRef", nullptr, AddRef, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "release", nullptr, Release, nullptr, nullptr, nullptr, napi_default, nullptr },

        // Script evaluation
        { "evaluateScript", nullptr, EvaluateScript, nullptr, nullptr, nullptr, napi_default, nullptr },

        // Error / Exception
        { "getException", nullptr, GetException, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "throwException", nullptr, ThrowException, nullptr, nullptr, nullptr, napi_default, nullptr },
    };
    napi_define_properties(env, exports, sizeof(desc) / sizeof(desc[0]), desc);
    return exports;
}
EXTERN_C_END

static napi_module demoModule = {
    .nm_version = 1,
    .nm_flags = 0,
    .nm_filename = nullptr,
    .nm_register_func = Init,
    .nm_modname = "quickjs",
    .nm_priv = ((void*)0),
    .reserved = { 0 },
};

extern "C" __attribute__((constructor)) void RegisterQuickjsModule(void)
{
    napi_module_register(&demoModule);
}
