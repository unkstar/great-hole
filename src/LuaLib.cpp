#include "LuaLib.hpp"

#include <array>
#include <memory>

#include <boost/asio/ip/address_v6.hpp>
#include <lua.hpp>

#include "Coroutine.hpp"
#include "EndpointFakeTcp.hpp"
#include "EndpointTun.hpp"
#include "EndpointTcpPool.hpp"
#include "EndpointUdp.hpp"
#include "EndpointUdpDynMux.hpp"
#include "EndpointUdpMux.hpp"
#include "ErrorCode.hpp"
#include "FilterXor.hpp"
#include "LuaInterface.hpp"
#include "Pipeline.hpp"
#include "FecConfig.hpp"
#include "FecPipeline.hpp"
#include "FecStats.hpp"
#include "ResolverCombinedEndpoint.hpp"
#include "ResolverHelper.hpp"

// IMPORTANT NOTE:
// Stack-Unwinding Yield Leak: C++ local variables (like std::shared_ptr<ResolverEndpoint>) inside yielding Lua C API
// functions. Since lua_yield uses a longjmp mechanism to suspend the Lua thread, standard C++ stack unwinding is
// bypassed, leaking any active local C++ objects in the function.

namespace gh {

static boost::asio::ip::address_v6 get_address(const char* str) {
  auto address = boost::asio::ip::make_address(str);
  if (address.is_v4()) {
    return boost::asio::ip::make_address_v6(boost::asio::ip::v4_mapped_t(), address.to_v4());
  } else {
    return address.to_v6();
  }
}

template <int f(lua_State* L)> static int safe_call(lua_State* L) {
  try {
    return f(L);
  } catch (std::exception const& e) {
    return luaL_error(L, e.what());
  }
}

template <void f(lua_State* L)> static int safe_yield(lua_State* L) {
  try {
    f(L);
    return lua_yield(L, 0);
  } catch (std::exception const& e) {
    return luaL_error(L, e.what());
  }
}

constexpr const char name_pipeline[] = "Hole.pipeline";
constexpr const char name_endpoint[] = "Hole.endpoint";
constexpr const char name_filter[] = "Hole.filter";
constexpr const char name_udp[] = "Hole.udp";
constexpr const char name_udp_mux_server[] = "Hole.udp-mux-server";
constexpr const char name_fec_shared_state[] = "Hole.fec-shared-state";
constexpr const char name_fec_pipeline[] = "Hole.fec-pipeline";
constexpr const char name_udp_dyn_mux[] = "Hole.udp-dyn-mux";
constexpr const char name_tcp_pool[] = "Hole.tcp-pool";
constexpr const char name_fake_tcp[] = "Hole.fake-tcp";
constexpr const char name_fec_stats[] = "Hole.fec-stats";

template <typename T, const char N[]> static int gc(lua_State* L) {
  typedef std::shared_ptr<T> P;
  ((P*)luaL_checkudata(L, 1, N))->~P();
  return 0;
}

static const struct luaL_Reg filter_metatable[] = {{"__gc", safe_call<gc<Filter, name_filter>>}, {NULL, NULL}};

static int filter_xor_new(lua_State* L) {
  auto c = lua_gettop(L);
  if (c != 1) {
    return luaL_error(L, "filter_xor: not enough arguments");
  }

  size_t len;
  auto s = lua_tolstring(L, 1, &len);
  if (len < 32 || s == NULL) {
    return luaL_error(L, "filter_xor: malformed xor key");
  }

  new (lua_newuserdata(L, sizeof(std::shared_ptr<Filter>)))
      std::shared_ptr<Filter>(new FilterXor(std::vector<char>(s, s + len)));
  luaL_getmetatable(L, name_filter);
  lua_setmetatable(L, -2);
  return 1;
}

static void pipeline_stop(lua_State* L) {
  auto& pipe = *(std::shared_ptr<Pipeline>*)luaL_checkudata(L, 1, name_pipeline);
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));

  interface.Schedule([&interface, pipe](this auto self, lua_State* L, int nres) -> Omni::Fiber::Coroutine<int> {
    co_await pipe->Stop();
    co_return 0;
  });
}

static auto pipeline_metatable = std::to_array<const struct luaL_Reg>({
    {.name = "__gc", .func = safe_call<gc<Pipeline, name_pipeline>>},
    {.name = "stop", .func = safe_yield<pipeline_stop>},
    {.name = NULL, .func = NULL},
});

static void pipeline_new(lua_State* L) {
  auto c = lua_gettop(L);
  if (c < 2) {
    throw std::runtime_error("pipeline: not enough arguments");
  }

  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));

  std::shared_ptr<EndpointInput> in = *(std::shared_ptr<Endpoint>*)luaL_checkudata(L, 1, name_endpoint);
  std::vector<std::shared_ptr<Filter>> filters(c - 2);
  for (auto i = 2; i < c; ++i) {
    filters[i - 2] = *(std::shared_ptr<Filter>*)luaL_checkudata(L, i, name_filter);
  }
  std::shared_ptr<EndpointOutput> out = *(std::shared_ptr<Endpoint>*)luaL_checkudata(L, c, name_endpoint);

  auto pipe = new (lua_newuserdata(L, sizeof(std::shared_ptr<Pipeline>)))
      std::shared_ptr<Pipeline>(new Pipeline(interface.GetContext(), in, filters, out));
  luaL_getmetatable(L, name_pipeline);
  lua_setmetatable(L, -2);

  interface.Schedule([&interface, pipe](this auto self, lua_State* L, int nres) -> Omni::Fiber::Coroutine<int> {
    ErrorCode err = co_await (*pipe)->Start();
    if (err) {
      throw boost::system::system_error(err, "pipeline start error");
    }
    co_return 1;
  });
}

// =========================== fec_shared_state ===========================
static void fec_shared_state_new(lua_State* L) {
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));

  new (lua_newuserdata(L, sizeof(std::shared_ptr<FecSharedState>)))
      std::shared_ptr<FecSharedState>(new FecSharedState());
  luaL_getmetatable(L, name_fec_shared_state);
  lua_setmetatable(L, -2);

  // Schedule a trivial fiber to balance lua_yield in safe_yield
  interface.Schedule([](this auto self, lua_State* L, int nres) -> Omni::Fiber::Coroutine<int> {
    co_return 1;
  });
}

static auto fec_shared_state_metatable = std::to_array<const struct luaL_Reg>({
    {.name = "__gc", .func = safe_call<gc<FecSharedState, name_fec_shared_state>>},
    {.name = NULL, .func = NULL},
});

// =========================== fec_pipeline ===========================
static void fec_pipeline_stop(lua_State* L) {
  auto& pipe = *(std::shared_ptr<FecPipeline>*)luaL_checkudata(L, 1, name_fec_pipeline);
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));

  interface.Schedule([&interface, pipe](this auto self, lua_State* L, int nres) -> Omni::Fiber::Coroutine<int> {
    co_await pipe->Stop();
    co_return 0;
  });
}

static auto fec_pipeline_metatable = std::to_array<const struct luaL_Reg>({
    {.name = "__gc", .func = safe_call<gc<FecPipeline, name_fec_pipeline>>},
    {.name = "stop", .func = safe_yield<fec_pipeline_stop>},
    {.name = NULL, .func = NULL},
});

// =========================== fec_stats (LLM-CSV 统计系统) ===========================
static auto fec_stats_metatable = std::to_array<const struct luaL_Reg>({
    {.name = "__gc", .func = safe_call<gc<FecStats, name_fec_stats>>},
    {.name = NULL, .func = NULL},
});

static int fec_stats_new(lua_State* L) {
  // hole.fec_stats({ enabled=true, interval_ms=60000, csv=true, csv_dir=..., ... })
  // 返回共享统计实例; 测试配置启用, 生产不创建 (默认 disabled 不影响数据面)
  FecStatsConfig sc;
  if (lua_istable(L, 1)) {
    lua_getfield(L, 1, "enabled");
    if (lua_isboolean(L, -1)) sc.enabled = lua_toboolean(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 1, "interval_ms");
    if (lua_isinteger(L, -1)) sc.interval_ms = (uint32_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 1, "csv");
    if (lua_isboolean(L, -1)) sc.csv = lua_toboolean(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 1, "csv_dir");
    if (lua_isstring(L, -1)) sc.csv_dir = lua_tostring(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 1, "csv_keep_days");
    if (lua_isinteger(L, -1)) sc.csv_keep_days = (uint32_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 1, "sys_interface");
    if (lua_isstring(L, -1)) sc.sys_interface = lua_tostring(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 1, "event_log");
    if (lua_isboolean(L, -1)) sc.event_log = lua_toboolean(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 1, "ring_buffer_sec");
    if (lua_isinteger(L, -1)) sc.ring_buffer_sec = (uint32_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
  }
  new (lua_newuserdata(L, sizeof(std::shared_ptr<FecStats>)))
      std::shared_ptr<FecStats>(std::make_shared<FecStats>(sc));
  luaL_getmetatable(L, name_fec_stats);
  lua_setmetatable(L, -2);
  return 1;
}

static void fec_pipeline_new(lua_State* L) {
  auto c = lua_gettop(L);
  if (c < 3) {
    throw std::runtime_error("fec_pipeline: not enough arguments");
  }

  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));

  std::shared_ptr<EndpointInput> in = *(std::shared_ptr<Endpoint>*)luaL_checkudata(L, 1, name_endpoint);

  // Parse filters from table at index 2
  luaL_checktype(L, 2, LUA_TTABLE);
  std::vector<std::shared_ptr<Filter>> filters;
  int filter_count = (int)lua_rawlen(L, 2);
  for (int i = 1; i <= filter_count; i++) {
    lua_rawgeti(L, 2, i);
    filters.push_back(*(std::shared_ptr<Filter>*)luaL_checkudata(L, -1, name_filter));
    lua_pop(L, 1);
  }

  std::shared_ptr<EndpointOutput> out = *(std::shared_ptr<Endpoint>*)luaL_checkudata(L, 3, name_endpoint);

  // Parse FecConfig from table at index 4 (optional)
  FecConfig cfg;
  bool is_encoder = true;
  if (c >= 4 && lua_istable(L, 4)) {
    lua_getfield(L, 4, "fec_codec");
    if (lua_isstring(L, -1)) cfg.fec_codec = lua_tostring(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "timeout_ms");
    if (lua_isinteger(L, -1)) cfg.timeout_ms = (uint32_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "overhead");
    if (lua_isnumber(L, -1)) cfg.overhead = (float)lua_tonumber(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "max_overhead");
    if (lua_isnumber(L, -1)) cfg.max_overhead = (float)lua_tonumber(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "repeat_ratio");
    if (lua_isnumber(L, -1)) cfg.repeat_ratio = (float)lua_tonumber(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "repeat_ratio_min");
    if (lua_isnumber(L, -1)) cfg.repeat_ratio_min = (float)lua_tonumber(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "repeat_ratio_max");
    if (lua_isnumber(L, -1)) cfg.repeat_ratio_max = (float)lua_tonumber(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "symbol_size");
    if (lua_isinteger(L, -1)) cfg.symbol_size = (uint32_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "mtu");
    if (lua_isinteger(L, -1)) cfg.mtu = (uint32_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "max_batch");
    if (lua_isinteger(L, -1)) cfg.max_batch = (uint32_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "interleave_depth");
    if (lua_isinteger(L, -1)) cfg.interleave_depth = (uint8_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "reorder_hold_ms");
    if (lua_isinteger(L, -1)) cfg.reorder_hold_ms = (uint32_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "obfuscate");
    if (lua_isboolean(L, -1)) cfg.obfuscate = lua_toboolean(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "iv_len");
    if (lua_isinteger(L, -1)) cfg.iv_len = (uint8_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "decode_window");
    if (lua_isinteger(L, -1)) cfg.decode_window = (uint32_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "ping_interval_ms");
    if (lua_isinteger(L, -1)) cfg.ping_interval_ms = (uint32_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "feedback_timeout_ms");
    if (lua_isinteger(L, -1)) cfg.feedback_timeout_ms = (uint32_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "feedback_stale_ms");
    if (lua_isinteger(L, -1)) cfg.feedback_stale_ms = (uint32_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "ping_loss_threshold");
    if (lua_isinteger(L, -1)) cfg.ping_loss_threshold = (uint32_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "decode_timeout_ms");
    if (lua_isinteger(L, -1)) cfg.decode_timeout_ms = (uint32_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "threads");
    if (lua_isinteger(L, -1)) cfg.threads = (int)lua_tointeger(L, -1);
    lua_pop(L, 1);

    // === Adaptive algorithm ===
    lua_getfield(L, 4, "algo");
    if (lua_isinteger(L, -1)) cfg.algo = (uint8_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "loss_window_groups");
    if (lua_isinteger(L, -1)) cfg.loss_window_groups = (uint32_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "loss_alpha");
    if (lua_isnumber(L, -1)) cfg.loss_alpha = (float)lua_tonumber(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "safety_margin");
    if (lua_isnumber(L, -1)) cfg.safety_margin = (float)lua_tonumber(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "loss_deadband");
    if (lua_isnumber(L, -1)) cfg.loss_deadband = (float)lua_tonumber(L, -1);
    lua_pop(L, 1);

    // === Controllable packet loss ===
    lua_getfield(L, 4, "test_drop_pattern");
    if (lua_isinteger(L, -1)) cfg.test_drop_pattern = (uint8_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "test_drop_rate");
    if (lua_isnumber(L, -1)) cfg.test_drop_rate = (float)lua_tonumber(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "test_drop_rate2");
    if (lua_isnumber(L, -1)) cfg.test_drop_rate2 = (float)lua_tonumber(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 4, "test_drop_burst");
    if (lua_isinteger(L, -1)) cfg.test_drop_burst = (uint32_t)lua_tointeger(L, -1);
    lua_pop(L, 1);

    lua_getfield(L, 4, "is_encoder");
    if (lua_isboolean(L, -1)) is_encoder = lua_toboolean(L, -1);
    lua_pop(L, 1);
  }
  if (c >= 5 && lua_isboolean(L, 5)) {
    is_encoder = lua_toboolean(L, 5);
  }

  // Parse optional fec_shared_state at index 6
  std::shared_ptr<FecSharedState> shared;
  if (c >= 6 && lua_isuserdata(L, 6)) {
    shared = *(std::shared_ptr<FecSharedState>*)luaL_checkudata(L, 6, name_fec_shared_state);
  }

  // Parse optional fec_stats at index 7 (统计系统, 由 hole.fec_stats 创建)
  if (c >= 7 && lua_isuserdata(L, 7)) {
    auto st = *(std::shared_ptr<FecStats>*)luaL_checkudata(L, 7, name_fec_stats);
    cfg.stats = st;
    // 注入 stats 到 in/out (Tun / UdpDynMux::Channel)
    if (st) {
      if (auto* tun = dynamic_cast<Tun*>(in.get())) tun->SetStats(st.get());
      if (auto* tun = dynamic_cast<Tun*>(out.get())) tun->SetStats(st.get());
      if (auto* ch = dynamic_cast<UdpDynMux::Channel*>(in.get())) ch->SetStats(st.get());
      if (auto* ch = dynamic_cast<UdpDynMux::Channel*>(out.get())) ch->SetStats(st.get());
    }
  }

  auto pipe = new (lua_newuserdata(L, sizeof(std::shared_ptr<FecPipeline>)))
      std::shared_ptr<FecPipeline>(new FecPipeline(interface.GetContext(), in, filters, out, cfg, is_encoder, shared));
  luaL_getmetatable(L, name_fec_pipeline);
  lua_setmetatable(L, -2);

  interface.Schedule([&interface, pipe](this auto self, lua_State* L, int nres) -> Omni::Fiber::Coroutine<int> {
    ErrorCode err = co_await (*pipe)->Start();
    if (err) {
      throw boost::system::system_error(err, "fec_pipeline start error");
    }
    co_return 1;
  });
}
static void endpoint_stop(lua_State* L) {

  auto& ep = *(std::shared_ptr<Endpoint>*)luaL_checkudata(L, 1, name_endpoint);
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));

  interface.Schedule([&interface, ep](this auto self, lua_State* L, int nres) -> Omni::Fiber::Coroutine<int> {
    co_await ep->Stop();
    co_return 0;
  });
}

static const struct luaL_Reg endpoint_metatable[] = {
    {"__gc", safe_call<gc<Endpoint, name_endpoint>>}, {"stop", safe_yield<endpoint_stop>}, {NULL, NULL}};

static void udp_create_channel(lua_State* L) {
  auto top = lua_gettop(L);
  if (top < 2 || top > 3) {
    throw std::runtime_error("udp_create_channel: invalid number of arguments");
  }

  auto& u = *(std::shared_ptr<Udp>*)luaL_checkudata(L, 1, name_udp);
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));

  std::shared_ptr<ResolverEndpoint> resolver;
  if (top == 2) {
    auto input = luaL_checkstring(L, 2);
    resolver = FindResolverEndpoint(input, u->GetResolveFor());
  } else {
    auto host = luaL_checkstring(L, 2);
    luaL_checkany(L, 3);
    auto port = lua_tostring(L, 3);
    if (!port) {
      throw std::runtime_error("udp_create_channel: port must be a number or a string");
    }
    resolver = std::make_shared<ResolverCombinedEndpoint>(FindResolverIp(host, u->GetResolveFor()),
                                                          FindResolverPort(port, u->GetResolveFor()));
  }

  auto ch = new (lua_newuserdata(L, sizeof(std::shared_ptr<Endpoint>))) std::shared_ptr<Endpoint>();
  luaL_getmetatable(L, name_endpoint);
  lua_setmetatable(L, -2);

  interface.Schedule([&interface, u, resolver = std::move(resolver), ch](this auto self, lua_State* L,
                                                                         int nres) -> Omni::Fiber::Coroutine<int> {
    *ch = co_await u->CreateChannel(resolver);
    co_return 1;
  });
}

static void udp_stop(lua_State* L) {
  auto& u = *(std::shared_ptr<Udp>*)luaL_checkudata(L, 1, name_udp);
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));

  interface.Schedule([&interface, u](this auto self, lua_State* L, int nres) -> Omni::Fiber::Coroutine<int> {
    co_await u->Stop();
    co_return 0;
  });
}

static const struct luaL_Reg udp_metatable[] = {{"__gc", safe_call<gc<Udp, name_udp>>},
                                                {"create_channel", safe_yield<udp_create_channel>},
                                                {"stop", safe_yield<udp_stop>},
                                                {NULL, NULL}};

static void udp_new(lua_State* L) {
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));
  std::shared_ptr<Udp>* udp;
  switch (lua_gettop(L)) {
  case 0:
    udp = new (lua_newuserdata(L, sizeof(std::shared_ptr<Udp>))) std::shared_ptr<Udp>(new Udp(interface.GetContext()));
    break;
  case 1: {
    auto bind = boost::asio::ip::udp::endpoint(boost::asio::ip::udp::v6(), (int)lua_tonumber(L, 1));
    udp = new (lua_newuserdata(L, sizeof(std::shared_ptr<Udp>)))
        std::shared_ptr<Udp>(new Udp(interface.GetContext(), bind));
    break;
  }
  default:
    throw std::runtime_error("udp: not enough arguments");
  }

  luaL_getmetatable(L, name_udp);
  lua_setmetatable(L, -2);

  interface.Schedule([&interface, udp](this auto self, lua_State* L, int nres) -> Omni::Fiber::Coroutine<int> {
    ErrorCode err = co_await (*udp)->Start();
    if (err) {
      throw boost::system::system_error(err, "udp start error");
    }
    co_return 1;
  });
}

// udp-mux-server
static void udp_mux_server_create_channel(lua_State* L) {
  auto top = lua_gettop(L);
  if (top < 2 || top > 4) {
    throw std::runtime_error("udp_mux_server_create_channel: invalid number of arguments");
  }

  auto id = (uint8_t)luaL_checknumber(L, 2);
  auto& u = *(std::shared_ptr<UdpMux>*)luaL_checkudata(L, 1, name_udp_mux_server);
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));

  std::shared_ptr<ResolverEndpoint> resolver = nullptr;
  if (top == 3) {
    auto input = luaL_checkstring(L, 3);
    resolver = FindResolverEndpoint(input, u->GetResolveFor());
  } else if (top == 4) {
    auto host = luaL_checkstring(L, 3);
    luaL_checkany(L, 4);
    auto port = lua_tostring(L, 4);
    if (!port) {
      throw std::runtime_error("udp_mux_server_create_channel: port must be a number or a string");
    }
    resolver = std::make_shared<ResolverCombinedEndpoint>(FindResolverIp(host, u->GetResolveFor()),
                                                          FindResolverPort(port, u->GetResolveFor()));
  }

  interface.Schedule([&interface, u, id, resolver = std::move(resolver)](this auto self, lua_State* L,
                                                                         int nres) -> Omni::Fiber::Coroutine<int> {
    auto ch = new (lua_newuserdata(L, sizeof(std::shared_ptr<Endpoint>))) std::shared_ptr<Endpoint>();
    luaL_getmetatable(L, name_endpoint);
    lua_setmetatable(L, -2);

    if (resolver) {
      *ch = co_await u->CreateChannel(id, resolver);
    } else {
      *ch = co_await u->CreateChannel(id);
    }
    co_return 1;
  });
}

static void udp_mux_server_stop(lua_State* L) {
  auto& u = *(std::shared_ptr<UdpMux>*)luaL_checkudata(L, 1, name_udp_mux_server);
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));

  interface.Schedule([&interface, u](this auto self, lua_State* L, int nres) -> Omni::Fiber::Coroutine<int> {
    co_await u->Stop();
    co_return 0;
  });
}

static const struct luaL_Reg udp_mux_server_metatable[] = {
    {"__gc", safe_call<gc<UdpMux, name_udp_mux_server>>},
    {"create_channel", safe_yield<udp_mux_server_create_channel>},
    {"stop", safe_yield<udp_mux_server_stop>},
    {NULL, NULL}};

static void udp_mux_server_new(lua_State* L) {
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));
  std::shared_ptr<UdpMux>* udp;
  switch (lua_gettop(L)) {
  case 0:
    udp = new (lua_newuserdata(L, sizeof(std::shared_ptr<UdpMux>)))
        std::shared_ptr<UdpMux>(new UdpMux(interface.GetContext()));
    break;
  case 1: {
    auto bind = boost::asio::ip::udp::endpoint(boost::asio::ip::udp::v6(), (int)lua_tonumber(L, 1));
    udp = new (lua_newuserdata(L, sizeof(std::shared_ptr<UdpMux>)))
        std::shared_ptr<UdpMux>(new UdpMux(interface.GetContext(), bind));
    break;
  }
  default:
    throw std::runtime_error("udp_mux_server: not enough arguments");
  }

  luaL_getmetatable(L, name_udp_mux_server);
  lua_setmetatable(L, -2);

  interface.Schedule([&interface, udp](this auto self, lua_State* L, int nres) -> Omni::Fiber::Coroutine<int> {
    ErrorCode err = co_await (*udp)->Start();
    if (err) {
      throw boost::system::system_error(err, "udp_mux_server start error");
    }
    co_return 1;
  });
}

// udp-dyn-mux
static void udp_dyn_mux_create_channel(lua_State* L) {
  auto top = lua_gettop(L);
  if (top < 2 || top > 4) {
    throw std::runtime_error("udp_dyn_mux_create_channel: invalid number of arguments");
  }

  size_t len;
  auto s = luaL_checklstring(L, 2, &len);
  if (len != 16) {
    throw std::runtime_error("udp_dyn_mux_create_channel: psk must be exactly 16 bytes");
  }
  UdpDynMux::PskType psk;
  std::copy_n(reinterpret_cast<const uint8_t*>(s), 16, psk.begin());

  auto& u = *(std::shared_ptr<UdpDynMux>*)luaL_checkudata(L, 1, name_udp_dyn_mux);
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));

  std::shared_ptr<ResolverEndpoint> resolver = nullptr;
  if (top == 3) {
    auto input = luaL_checkstring(L, 3);
    resolver = FindResolverEndpoint(input, u->GetResolveFor());
  } else if (top == 4) {
    auto host = luaL_checkstring(L, 3);
    luaL_checkany(L, 4);
    auto port = lua_tostring(L, 4);
    if (!port) {
      throw std::runtime_error("udp_dyn_mux_create_channel: port must be a number or a string");
    }
    resolver = std::make_shared<ResolverCombinedEndpoint>(FindResolverIp(host, u->GetResolveFor()),
                                                          FindResolverPort(port, u->GetResolveFor()));
  }

  auto ch = new (lua_newuserdata(L, sizeof(std::shared_ptr<Endpoint>))) std::shared_ptr<Endpoint>();
  luaL_getmetatable(L, name_endpoint);
  lua_setmetatable(L, -2);

  interface.Schedule([&interface, u, psk, resolver = std::move(resolver), ch](this auto self, lua_State* L,
                                                                         int nres) -> Omni::Fiber::Coroutine<int> {
    if (resolver) {
      *ch = co_await u->CreateChannel(psk, resolver);
    } else {
      *ch = co_await u->CreateChannel(psk);
    }
    co_return 1;
  });
}

static void udp_dyn_mux_stop(lua_State* L) {
  auto& u = *(std::shared_ptr<UdpDynMux>*)luaL_checkudata(L, 1, name_udp_dyn_mux);
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));

  interface.Schedule([&interface, u](this auto self, lua_State* L, int nres) -> Omni::Fiber::Coroutine<int> {
    co_await u->Stop();
    co_return 0;
  });
}

static const struct luaL_Reg udp_dyn_mux_metatable[] = {
    {"__gc", safe_call<gc<UdpDynMux, name_udp_dyn_mux>>},
    {"create_channel", safe_yield<udp_dyn_mux_create_channel>},
    {"stop", safe_yield<udp_dyn_mux_stop>},
    {NULL, NULL}};

static void udp_dyn_mux_new(lua_State* L) {
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));
  std::shared_ptr<UdpDynMux>* udp;
  switch (lua_gettop(L)) {
  case 0:
    udp = new (lua_newuserdata(L, sizeof(std::shared_ptr<UdpDynMux>)))
        std::shared_ptr<UdpDynMux>(new UdpDynMux(interface.GetContext()));
    break;
  case 1: {
    auto bind = boost::asio::ip::udp::endpoint(boost::asio::ip::udp::v6(), (int)lua_tonumber(L, 1));
    udp = new (lua_newuserdata(L, sizeof(std::shared_ptr<UdpDynMux>)))
        std::shared_ptr<UdpDynMux>(new UdpDynMux(interface.GetContext(), bind));
    break;
  }
  default:
    throw std::runtime_error("udp_dyn_mux: not enough arguments");
  }

  luaL_getmetatable(L, name_udp_dyn_mux);
  lua_setmetatable(L, -2);

  interface.Schedule([&interface, udp](this auto self, lua_State* L, int nres) -> Omni::Fiber::Coroutine<int> {
    ErrorCode err = co_await (*udp)->Start();
    if (err) {
      throw boost::system::system_error(err, "udp_dyn_mux start error");
    }
    co_return 1;
  });
}

// =========================== tcp_pool ===========================
static TcpPoolConfig parse_tcp_pool_config(lua_State* L, int idx) {
  TcpPoolConfig cfg;
  if (!lua_istable(L, idx)) return cfg;

  lua_getfield(L, idx, "cipher");
  if (lua_isstring(L, -1)) cfg.cipher = ParseTcpPoolCipher(lua_tostring(L, -1));
  lua_pop(L, 1);

  lua_getfield(L, idx, "bbr");
  if (lua_isboolean(L, -1)) cfg.bbr = lua_toboolean(L, -1);
  lua_pop(L, 1);

  lua_getfield(L, idx, "tarpit_min_ms");
  if (lua_isinteger(L, -1)) cfg.tarpit_min_ms = static_cast<uint32_t>(lua_tointeger(L, -1));
  lua_pop(L, 1);

  lua_getfield(L, idx, "tarpit_max_ms");
  if (lua_isinteger(L, -1)) cfg.tarpit_max_ms = static_cast<uint32_t>(lua_tointeger(L, -1));
  lua_pop(L, 1);

  lua_getfield(L, idx, "max_tarpit_conns");
  if (lua_isinteger(L, -1)) cfg.max_tarpit_conns = static_cast<std::size_t>(lua_tointeger(L, -1));
  lua_pop(L, 1);

  lua_getfield(L, idx, "replay_window_sec");
  if (lua_isinteger(L, -1)) cfg.replay_window_sec = static_cast<uint32_t>(lua_tointeger(L, -1));
  lua_pop(L, 1);

  lua_getfield(L, idx, "max_server_conns");
  if (lua_isinteger(L, -1)) cfg.max_server_conns = static_cast<std::size_t>(lua_tointeger(L, -1));
  lua_pop(L, 1);

  return cfg;
}

static TcpPoolChannelConfig parse_tcp_pool_channel_config(lua_State* L, int idx) {
  TcpPoolChannelConfig cfg;
  if (!lua_istable(L, idx)) return cfg;

  lua_getfield(L, idx, "conns");
  if (lua_isinteger(L, -1)) cfg.conns = static_cast<std::size_t>(lua_tointeger(L, -1));
  lua_pop(L, 1);

  lua_getfield(L, idx, "affinity");
  if (lua_isstring(L, -1)) cfg.affinity = ParseTcpPoolAffinity(lua_tostring(L, -1));
  lua_pop(L, 1);

  lua_getfield(L, idx, "prio_max_unsent");
  if (lua_isinteger(L, -1)) cfg.prio_max_unsent = static_cast<int>(lua_tointeger(L, -1));
  lua_pop(L, 1);

  lua_getfield(L, idx, "tcp_max_unsent");
  if (lua_isinteger(L, -1)) cfg.tcp_max_unsent = static_cast<int>(lua_tointeger(L, -1));
  lua_pop(L, 1);

  lua_getfield(L, idx, "udp_max_unsent");
  if (lua_isinteger(L, -1)) cfg.udp_max_unsent = static_cast<int>(lua_tointeger(L, -1));
  lua_pop(L, 1);

  lua_getfield(L, idx, "udp_spillover");
  if (lua_isinteger(L, -1)) cfg.udp_spillover = static_cast<int>(lua_tointeger(L, -1));
  lua_pop(L, 1);

  lua_getfield(L, idx, "keepalive_ms");
  if (lua_isinteger(L, -1)) cfg.keepalive_ms = static_cast<uint32_t>(lua_tointeger(L, -1));
  lua_pop(L, 1);

  lua_getfield(L, idx, "timeout_ms");
  if (lua_isinteger(L, -1)) cfg.timeout_ms = static_cast<uint32_t>(lua_tointeger(L, -1));
  lua_pop(L, 1);

  lua_getfield(L, idx, "stall_min_ms");
  if (lua_isinteger(L, -1)) cfg.stall_min_ms = static_cast<uint32_t>(lua_tointeger(L, -1));
  lua_pop(L, 1);

  lua_getfield(L, idx, "rotate_sec");
  if (lua_isinteger(L, -1)) cfg.rotate_sec = static_cast<uint32_t>(lua_tointeger(L, -1));
  lua_pop(L, 1);

  lua_getfield(L, idx, "recv_buf");
  if (lua_isinteger(L, -1)) cfg.recv_buf = static_cast<int>(lua_tointeger(L, -1));
  lua_pop(L, 1);

  lua_getfield(L, idx, "send_buf");
  if (lua_isinteger(L, -1)) cfg.send_buf = static_cast<int>(lua_tointeger(L, -1));
  lua_pop(L, 1);

  return cfg;
}

static void tcp_pool_create_channel(lua_State* L) {
  auto top = lua_gettop(L);
  if (top < 2 || top > 5) {
    throw std::runtime_error("tcp_pool:create_channel: invalid number of arguments");
  }

  auto& pool = *(std::shared_ptr<TcpPool>*)luaL_checkudata(L, 1, name_tcp_pool);
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));

  size_t psk_len = 0;
  const char* psk_ptr = luaL_checklstring(L, 2, &psk_len);
  if (psk_len < 16) {
    throw std::runtime_error("tcp_pool:create_channel: psk must be at least 16 bytes");
  }
  std::vector<uint8_t> psk(reinterpret_cast<const uint8_t*>(psk_ptr),
                           reinterpret_cast<const uint8_t*>(psk_ptr) + psk_len);

  std::shared_ptr<ResolverEndpoint> resolver = nullptr;
  TcpPoolChannelConfig ch_cfg;

  if (top == 3) {
    if (lua_istable(L, 3)) {
      ch_cfg = parse_tcp_pool_channel_config(L, 3);
    } else {
      auto input = luaL_checkstring(L, 3);
      resolver = FindResolverEndpoint(input, pool->GetResolveFor());
    }
  } else if (top == 4) {
    if (lua_istable(L, 4)) {
      auto input = luaL_checkstring(L, 3);
      resolver = FindResolverEndpoint(input, pool->GetResolveFor());
      ch_cfg = parse_tcp_pool_channel_config(L, 4);
    } else {
      auto host = luaL_checkstring(L, 3);
      luaL_checkany(L, 4);
      auto port = lua_tostring(L, 4);
      if (!port) {
        throw std::runtime_error("tcp_pool:create_channel: port must be a number or string");
      }
      resolver = std::make_shared<ResolverCombinedEndpoint>(FindResolverIp(host, pool->GetResolveFor()),
                                                            FindResolverPort(port, pool->GetResolveFor()));
    }
  } else if (top == 5) {
    auto host = luaL_checkstring(L, 3);
    luaL_checkany(L, 4);
    auto port = lua_tostring(L, 4);
    if (!port) {
      throw std::runtime_error("tcp_pool:create_channel: port must be a number or string");
    }
    resolver = std::make_shared<ResolverCombinedEndpoint>(FindResolverIp(host, pool->GetResolveFor()),
                                                          FindResolverPort(port, pool->GetResolveFor()));
    ch_cfg = parse_tcp_pool_channel_config(L, 5);
  }

  auto ch = new (lua_newuserdata(L, sizeof(std::shared_ptr<Endpoint>))) std::shared_ptr<Endpoint>();
  luaL_getmetatable(L, name_endpoint);
  lua_setmetatable(L, -2);

  interface.Schedule([pool, psk = std::move(psk), resolver = std::move(resolver), ch_cfg, ch](
                         this auto self, lua_State* L, int nres) -> Omni::Fiber::Coroutine<int> {
    if (resolver) {
      *ch = co_await pool->CreateChannel(std::move(psk), std::move(resolver), ch_cfg);
    } else {
      *ch = co_await pool->CreateChannel(std::move(psk), ch_cfg);
    }
    co_return 1;
  });
}

static void tcp_pool_stop(lua_State* L) {
  auto& pool = *(std::shared_ptr<TcpPool>*)luaL_checkudata(L, 1, name_tcp_pool);
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));

  interface.Schedule([pool](this auto self, lua_State* L, int nres) -> Omni::Fiber::Coroutine<int> {
    co_await pool->Stop();
    co_return 0;
  });
}

static int tcp_pool_channel_stats(lua_State* L) {
  auto& ep = *(std::shared_ptr<Endpoint>*)luaL_checkudata(L, 2, name_endpoint);
  auto* ch = dynamic_cast<TcpPool::Channel*>(ep.get());
  if (!ch) {
    return luaL_error(L, "tcp_pool:channel_stats: endpoint is not a TcpPool::Channel");
  }
  auto st = ch->GetStatsSnapshot();
  lua_createtable(L, 0, 14);
  auto set_int = [&](const char* k, uint64_t v) {
    lua_pushinteger(L, static_cast<lua_Integer>(v));
    lua_setfield(L, -2, k);
  };
  set_int("ready_conns", st.ready_conns);
  set_int("tx_packets", st.tx_packets);
  set_int("rx_packets", st.rx_packets);
  set_int("tx_bytes", st.tx_bytes);
  set_int("rx_bytes", st.rx_bytes);
  set_int("tx_records", st.tx_records);
  set_int("rx_records", st.rx_records);
  set_int("aqm_drops_tcp", st.aqm_drops_tcp);
  set_int("aqm_drops_udp", st.aqm_drops_udp);
  set_int("auth_failures", st.auth_failures);
  set_int("tarpit_activations", st.tarpit_activations);
  set_int("reconnects", st.reconnects);
  set_int("min_rtt_us", st.min_rtt_us);
  set_int("max_rtt_us", st.max_rtt_us);
  return 1;
}

static const struct luaL_Reg tcp_pool_metatable[] = {
    {"__gc", safe_call<gc<TcpPool, name_tcp_pool>>},
    {"create_channel", safe_yield<tcp_pool_create_channel>},
    {"channel_stats", safe_call<tcp_pool_channel_stats>},
    {"stop", safe_yield<tcp_pool_stop>},
    {NULL, NULL}};

static void tcp_pool_new(lua_State* L) {
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));
  const int top = lua_gettop(L);

  TcpPoolConfig cfg;
  std::optional<boost::asio::ip::tcp::endpoint> bind_ep;

  if (top == 0) {
    // Client-only pool with defaults
  } else if (top == 1 && lua_istable(L, 1)) {
    cfg = parse_tcp_pool_config(L, 1);
  } else if (top >= 1 && top <= 2) {
    if (lua_isinteger(L, 1) || lua_isnumber(L, 1)) {
      int port = static_cast<int>(lua_tointeger(L, 1));
      if (port < 0 || port > 65535) {
        throw std::runtime_error("tcp_pool: port out of range");
      }
      bind_ep = boost::asio::ip::tcp::endpoint(boost::asio::ip::tcp::v6(), static_cast<uint16_t>(port));
    } else if (lua_isstring(L, 1)) {
      std::string s = lua_tostring(L, 1);
      auto pos = s.rfind(':');
      if (pos == std::string::npos) {
        throw std::runtime_error("tcp_pool: bind string must be 'host:port'");
      }
      std::string host = s.substr(0, pos);
      if (!host.empty() && host.front() == '[' && host.back() == ']') {
        host = host.substr(1, host.size() - 2);
      }
      int port = std::stoi(s.substr(pos + 1));
      auto addr = boost::asio::ip::make_address(host);
      bind_ep = boost::asio::ip::tcp::endpoint(addr, static_cast<uint16_t>(port));
    } else {
      throw std::runtime_error("tcp_pool: first argument must be port, 'host:port', or options table");
    }
    if (top == 2) {
      cfg = parse_tcp_pool_config(L, 2);
    }
  } else {
    throw std::runtime_error("tcp_pool: too many arguments");
  }

  std::shared_ptr<TcpPool>* pool;
  if (bind_ep.has_value()) {
    pool = new (lua_newuserdata(L, sizeof(std::shared_ptr<TcpPool>)))
        std::shared_ptr<TcpPool>(std::make_shared<TcpPool>(interface.GetContext(), *bind_ep, cfg));
  } else {
    pool = new (lua_newuserdata(L, sizeof(std::shared_ptr<TcpPool>)))
        std::shared_ptr<TcpPool>(std::make_shared<TcpPool>(interface.GetContext(), cfg));
  }

  luaL_getmetatable(L, name_tcp_pool);
  lua_setmetatable(L, -2);

  interface.Schedule([pool](this auto self, lua_State* L, int nres) -> Omni::Fiber::Coroutine<int> {
    ErrorCode err = co_await (*pool)->Start();
    if (err) {
      throw boost::system::system_error(err, "tcp_pool start error");
    }
    co_return 1;
  });
}

// =========================== fake_tcp ===========================
static FakeTcpConfig parse_fake_tcp_config(lua_State* L, int idx) {
  FakeTcpConfig cfg;
  if (!lua_istable(L, idx)) {
    throw std::runtime_error("fake_tcp: expected options table");
  }

  lua_getfield(L, idx, "tun");
  if (lua_isstring(L, -1)) {
    cfg.tun_name = lua_tostring(L, -1);
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "local_ip");
  if (lua_isstring(L, -1)) {
    cfg.local_ip = lua_tostring(L, -1);
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "local_port");
  if (lua_isinteger(L, -1) || lua_isnumber(L, -1)) {
    int p = static_cast<int>(lua_tointeger(L, -1));
    if (p < 0 || p > 65535) {
      lua_pop(L, 1);
      throw std::runtime_error("fake_tcp: local_port out of range");
    }
    cfg.local_port = static_cast<uint16_t>(p);
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "cipher");
  if (lua_isstring(L, -1)) {
    cfg.cipher = ParseTcpPoolCipher(lua_tostring(L, -1));
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "verify_checksum");
  if (lua_isboolean(L, -1)) {
    cfg.verify_checksum = lua_toboolean(L, -1);
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "tarpit_min_ms");
  if (lua_isinteger(L, -1)) {
    cfg.tarpit_min_ms = static_cast<uint32_t>(lua_tointeger(L, -1));
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "tarpit_max_ms");
  if (lua_isinteger(L, -1)) {
    cfg.tarpit_max_ms = static_cast<uint32_t>(lua_tointeger(L, -1));
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "max_tarpit_conns");
  if (lua_isinteger(L, -1)) {
    cfg.max_tarpit_conns = static_cast<std::size_t>(lua_tointeger(L, -1));
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "replay_window_sec");
  if (lua_isinteger(L, -1)) {
    cfg.replay_window_sec = static_cast<uint32_t>(lua_tointeger(L, -1));
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "max_server_conns");
  if (lua_isinteger(L, -1)) {
    cfg.max_server_conns = static_cast<std::size_t>(lua_tointeger(L, -1));
  }
  lua_pop(L, 1);

  return cfg;
}

static FakeTcpChannelConfig parse_fake_tcp_channel_config(lua_State* L, int idx) {
  FakeTcpChannelConfig cfg;
  if (!lua_istable(L, idx)) {
    return cfg;
  }

  lua_getfield(L, idx, "conns");
  if (lua_isinteger(L, -1)) {
    cfg.conns = static_cast<std::size_t>(lua_tointeger(L, -1));
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "affinity");
  if (lua_isstring(L, -1)) {
    cfg.affinity = ParseTcpPoolAffinity(lua_tostring(L, -1));
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "max_tx_mbps");
  if (lua_isnumber(L, -1)) {
    cfg.max_tx_mbps = static_cast<double>(lua_tonumber(L, -1));
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "min_tx_mbps");
  if (lua_isnumber(L, -1)) {
    cfg.min_tx_mbps = static_cast<double>(lua_tonumber(L, -1));
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "inflight_cap_bytes");
  if (lua_isinteger(L, -1)) {
    cfg.inflight_cap_bytes = static_cast<uint32_t>(lua_tointeger(L, -1));
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "rtt_inflate_ms");
  if (lua_isinteger(L, -1)) {
    cfg.rtt_inflate_ms = static_cast<uint32_t>(lua_tointeger(L, -1));
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "keepalive_ms");
  if (lua_isinteger(L, -1)) {
    cfg.keepalive_ms = static_cast<uint32_t>(lua_tointeger(L, -1));
  }
  lua_pop(L, 1);

  lua_getfield(L, idx, "timeout_ms");
  if (lua_isinteger(L, -1)) {
    cfg.timeout_ms = static_cast<uint32_t>(lua_tointeger(L, -1));
  }
  lua_pop(L, 1);

  return cfg;
}

static void fake_tcp_create_channel(lua_State* L) {
  const int top = lua_gettop(L);
  if (top < 2 || top > 5) {
    throw std::runtime_error("fake_tcp:create_channel: invalid number of arguments");
  }

  auto* ftcp_ud = static_cast<std::shared_ptr<FakeTcp>*>(luaL_testudata(L, 1, name_fake_tcp));
  if (!ftcp_ud) {
    throw std::runtime_error("fake_tcp:create_channel: self must be Hole.fake-tcp");
  }
  auto& ftcp = *ftcp_ud;
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));

  size_t psk_len = 0;
  const char* psk_ptr = lua_tolstring(L, 2, &psk_len);
  if (!psk_ptr || psk_len < 16) {
    throw std::runtime_error("fake_tcp:create_channel: psk must be a string of at least 16 bytes");
  }

  FakeTcpChannelConfig ch_cfg;
  const char* single_ep_str = nullptr;
  const char* host_str = nullptr;
  const char* port_str = nullptr;

  if (top == 3) {
    if (lua_istable(L, 3)) {
      ch_cfg = parse_fake_tcp_channel_config(L, 3);
    } else if (lua_isstring(L, 3)) {
      single_ep_str = lua_tostring(L, 3);
    } else {
      throw std::runtime_error("fake_tcp:create_channel: arg 3 must be endpoint string or options table");
    }
  } else if (top == 4) {
    if (lua_istable(L, 4)) {
      if (!lua_isstring(L, 3)) {
        throw std::runtime_error("fake_tcp:create_channel: arg 3 must be endpoint string");
      }
      single_ep_str = lua_tostring(L, 3);
      ch_cfg = parse_fake_tcp_channel_config(L, 4);
    } else {
      if (!lua_isstring(L, 3)) {
        throw std::runtime_error("fake_tcp:create_channel: host must be string");
      }
      host_str = lua_tostring(L, 3);
      port_str = lua_tostring(L, 4);
      if (!port_str) {
        throw std::runtime_error("fake_tcp:create_channel: port must be number or string");
      }
    }
  } else if (top == 5) {
    if (!lua_isstring(L, 3)) {
      throw std::runtime_error("fake_tcp:create_channel: host must be string");
    }
    host_str = lua_tostring(L, 3);
    port_str = lua_tostring(L, 4);
    if (!port_str) {
      throw std::runtime_error("fake_tcp:create_channel: port must be number or string");
    }
    ch_cfg = parse_fake_tcp_channel_config(L, 5);
  }

  std::vector<uint8_t> psk(reinterpret_cast<const uint8_t*>(psk_ptr),
                           reinterpret_cast<const uint8_t*>(psk_ptr) + psk_len);
  std::shared_ptr<ResolverEndpoint> resolver = nullptr;
  if (single_ep_str) {
    resolver = FindResolverEndpoint(single_ep_str, ftcp->GetResolveFor());
  } else if (host_str && port_str) {
    resolver = std::make_shared<ResolverCombinedEndpoint>(
        FindResolverIp(host_str, ftcp->GetResolveFor()),
        FindResolverPort(port_str, ftcp->GetResolveFor()));
  }

  auto ch = new (lua_newuserdata(L, sizeof(std::shared_ptr<Endpoint>))) std::shared_ptr<Endpoint>();
  luaL_getmetatable(L, name_endpoint);
  lua_setmetatable(L, -2);

  interface.Schedule([ftcp, psk = std::move(psk), resolver = std::move(resolver), ch_cfg, ch](
                         this auto self, lua_State* L, int nres) -> Omni::Fiber::Coroutine<int> {
    if (resolver) {
      *ch = co_await ftcp->CreateChannel(std::move(psk), std::move(resolver), ch_cfg);
    } else {
      *ch = co_await ftcp->CreateChannel(std::move(psk), ch_cfg);
    }
    co_return 1;
  });
}

static void fake_tcp_stop(lua_State* L) {
  auto* ftcp_ud = static_cast<std::shared_ptr<FakeTcp>*>(luaL_testudata(L, 1, name_fake_tcp));
  if (!ftcp_ud) {
    throw std::runtime_error("fake_tcp:stop: self must be Hole.fake-tcp");
  }
  auto ftcp = *ftcp_ud;
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));

  interface.Schedule([ftcp](this auto self, lua_State* L, int nres) -> Omni::Fiber::Coroutine<int> {
    co_await ftcp->Stop();
    co_return 0;
  });
}

static int fake_tcp_channel_stats(lua_State* L) {
  auto& ep = *(std::shared_ptr<Endpoint>*)luaL_checkudata(L, 2, name_endpoint);
  auto* ch = dynamic_cast<FakeTcp::Channel*>(ep.get());
  if (!ch) {
    return luaL_error(L, "fake_tcp:stats: endpoint is not a FakeTcp::Channel");
  }
  auto st = ch->GetStatsSnapshot();
  lua_createtable(L, 0, 15);
  auto set_int = [&](const char* k, uint64_t v) {
    lua_pushinteger(L, static_cast<lua_Integer>(v));
    lua_setfield(L, -2, k);
  };
  set_int("ready_conns", st.ready_conns);
  set_int("tx_packets", st.tx_packets);
  set_int("rx_packets", st.rx_packets);
  set_int("tx_bytes", st.tx_bytes);
  set_int("rx_bytes", st.rx_bytes);
  set_int("ooo_direct_deliveries", st.ooo_direct_deliveries);
  set_int("hole_patch_retransmits", st.hole_patch_retransmits);
  set_int("rto_retransmits", st.rto_retransmits);
  set_int("sack_acks_sent", st.sack_acks_sent);
  set_int("aqm_drops", st.aqm_drops);
  set_int("auth_failures", st.auth_failures);
  set_int("reconnects", st.reconnects);
  set_int("srtt_ms", st.srtt_ms);
  set_int("min_rtt_ms", st.min_rtt_ms);
  lua_pushnumber(L, st.cur_pacing_mbps);
  lua_setfield(L, -2, "cur_pacing_mbps");
  return 1;
}

static const struct luaL_Reg fake_tcp_metatable[] = {
    {"__gc", safe_call<gc<FakeTcp, name_fake_tcp>>},
    {"create_channel", safe_yield<fake_tcp_create_channel>},
    {"stats", safe_call<fake_tcp_channel_stats>},
    {"channel_stats", safe_call<fake_tcp_channel_stats>},
    {"stop", safe_yield<fake_tcp_stop>},
    {NULL, NULL}};

static void fake_tcp_new(lua_State* L) {
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));
  if (lua_gettop(L) != 1 || !lua_istable(L, 1)) {
    throw std::runtime_error("fake_tcp: expected single options table argument");
  }
  FakeTcpConfig cfg = parse_fake_tcp_config(L, 1);

  auto* ftcp = new (lua_newuserdata(L, sizeof(std::shared_ptr<FakeTcp>)))
      std::shared_ptr<FakeTcp>(std::make_shared<FakeTcp>(interface.GetContext(), std::move(cfg)));

  luaL_getmetatable(L, name_fake_tcp);
  lua_setmetatable(L, -2);

  interface.Schedule([ftcp](this auto self, lua_State* L, int nres) -> Omni::Fiber::Coroutine<int> {
    ErrorCode err = co_await (*ftcp)->Start();
    if (err) {
      throw boost::system::system_error(err, "fake_tcp start error");
    }
    co_return 1;
  });
}

// =========================== tun ===========================
static void tun_new(lua_State* L) {
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));

  if (lua_gettop(L) != 1) {
    throw std::runtime_error("tun: not enough arguments");
  }

  auto tun = new (lua_newuserdata(L, sizeof(std::shared_ptr<Endpoint>)))
      std::shared_ptr<Endpoint>(new Tun(interface.GetContext(), lua_tostring(L, 1)));
  luaL_getmetatable(L, name_endpoint);
  lua_setmetatable(L, -2);

  interface.Schedule([&interface, tun](this auto self, lua_State* L, int nres) -> Omni::Fiber::Coroutine<int> {
    ErrorCode err = co_await (*tun)->Start();
    if (err) {
      throw boost::system::system_error(err, "tun start error");
    }
    co_return 1;
  });
}

static void hole_wait_for_exit(lua_State* L) {
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));

  interface.Schedule([&interface](this auto self, lua_State* L, int nres) -> Omni::Fiber::Coroutine<int> {
    co_await interface.GetStopSignal();
    co_return 0;
  });
}

// =========================== pipeline ===========================
static auto hole = std::to_array<const struct luaL_Reg>({
    {.name = "filter_xor", .func = safe_call<filter_xor_new>},
    {.name = NULL, .func = NULL},
});

// =========================== pipe io object ===========================
static auto hole_io_object = std::to_array<const struct luaL_Reg>({
    {.name = "wait_for_exit", .func = safe_yield<hole_wait_for_exit>},
    {.name = "pipeline", .func = safe_yield<pipeline_new>},
    {.name = "tun", .func = safe_yield<tun_new>},
    {.name = "udp", .func = safe_yield<udp_new>},
    {.name = "udp_mux_server", .func = safe_yield<udp_mux_server_new>},
    {.name = "fec_shared_state", .func = safe_yield<fec_shared_state_new>},
    {.name = "fec_pipeline", .func = safe_yield<fec_pipeline_new>},
    {.name = "udp_dyn_mux", .func = safe_yield<udp_dyn_mux_new>},
    {.name = "tcp_pool", .func = safe_yield<tcp_pool_new>},
    {.name = "fake_tcp", .func = safe_yield<fake_tcp_new>},
    {.name = "fec_stats", .func = safe_call<fec_stats_new>},
    {.name = NULL, .func = NULL},
});

static int hole_open(lua_State* L) {
  auto& interface = *(LuaInterface*)lua_touserdata(L, lua_upvalueindex(1));

  luaL_checkversion(L);
  auto size = hole.size() - 1 + hole_io_object.size() - 1;
  lua_createtable(L, 0, size);
  luaL_setfuncs(L, hole.data(), 0);
  lua_pushlightuserdata(L, &interface);
  luaL_setfuncs(L, hole_io_object.data(), 1);

  luaL_newmetatable(L, name_udp);
  lua_pushvalue(L, -1);           /* push metatable */
  lua_setfield(L, -2, "__index"); /* metatable.__index = metatable */
  lua_pushlightuserdata(L, &interface);
  luaL_setfuncs(L, udp_metatable, 1);
  lua_pop(L, 1);

  luaL_newmetatable(L, name_udp_mux_server);
  lua_pushvalue(L, -1);           /* push metatable */
  lua_setfield(L, -2, "__index"); /* metatable.__index = metatable */
  lua_pushlightuserdata(L, &interface);
  luaL_setfuncs(L, udp_mux_server_metatable, 1);
  lua_pop(L, 1);

  luaL_newmetatable(L, name_udp_dyn_mux);
  lua_pushvalue(L, -1);           /* push metatable */
  lua_setfield(L, -2, "__index"); /* metatable.__index = metatable */
  lua_pushlightuserdata(L, &interface);
  luaL_setfuncs(L, udp_dyn_mux_metatable, 1);
  lua_pop(L, 1);

  luaL_newmetatable(L, name_tcp_pool);
  lua_pushvalue(L, -1);           /* push metatable */
  lua_setfield(L, -2, "__index"); /* metatable.__index = metatable */
  lua_pushlightuserdata(L, &interface);
  luaL_setfuncs(L, tcp_pool_metatable, 1);
  lua_pop(L, 1);

  luaL_newmetatable(L, name_fake_tcp);
  lua_pushvalue(L, -1);           /* push metatable */
  lua_setfield(L, -2, "__index"); /* metatable.__index = metatable */
  lua_pushlightuserdata(L, &interface);
  luaL_setfuncs(L, fake_tcp_metatable, 1);
  lua_pop(L, 1);

  luaL_newmetatable(L, name_endpoint);
  lua_pushvalue(L, -1);           /* push metatable */
  lua_setfield(L, -2, "__index"); /* metatable.__index = metatable */
  lua_pushlightuserdata(L, &interface);
  luaL_setfuncs(L, endpoint_metatable, 1);
  lua_pop(L, 1);

  luaL_newmetatable(L, name_pipeline);
  lua_pushvalue(L, -1);           /* push metatable */
  lua_setfield(L, -2, "__index"); /* metatable.__index = metatable */
  lua_pushlightuserdata(L, &interface);
  luaL_setfuncs(L, pipeline_metatable.data(), 1);
  luaL_newmetatable(L, name_fec_pipeline);
  lua_pushvalue(L, -1);
  lua_setfield(L, -2, "__index");
  lua_pushlightuserdata(L, &interface);
  luaL_setfuncs(L, fec_pipeline_metatable.data(), 1);
  lua_pop(L, 1);
  lua_pop(L, 1);

  luaL_newmetatable(L, name_fec_shared_state);
  lua_pushvalue(L, -1);
  lua_setfield(L, -2, "__index");
  luaL_setfuncs(L, fec_shared_state_metatable.data(), 0);
  lua_pop(L, 1);

  luaL_newmetatable(L, name_fec_stats);
  lua_pushvalue(L, -1);
  lua_setfield(L, -2, "__index");
  luaL_setfuncs(L, fec_stats_metatable.data(), 0);
  lua_pop(L, 1);

  luaL_newmetatable(L, name_filter);
  lua_pushvalue(L, -1);           /* push metatable */
  lua_setfield(L, -2, "__index"); /* metatable.__index = metatable */
  luaL_setfuncs(L, filter_metatable, 0);
  lua_pop(L, 1);

  return 1;
}

static const char module_name[] = "hole";

void luaopen_hole(lua_State* L, LuaInterface& interface) {
  luaL_getsubtable(L, LUA_REGISTRYINDEX, "_LOADED");
  lua_getfield(L, -1, module_name); /* _LOADED[modname] */
  if (!lua_toboolean(L, -1)) {      /* package not already loaded? */
    lua_pop(L, 1);                  /* remove field */
    lua_pushlightuserdata(L, &interface);
    lua_pushcclosure(L, hole_open, 1);
    lua_call(L, 0, 1);                /* call 'openf' to open module */
    lua_pushvalue(L, -1);             /* make copy of module (call result) */
    lua_setfield(L, -3, module_name); /* _LOADED[modname] = module */
  }
  lua_remove(L, -2);             /* remove _LOADED table */
  lua_setglobal(L, module_name); /* _G[modname] = module */
}

} // namespace gh