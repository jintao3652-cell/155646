import unittest

from xfly_client.fsd.session import FsdSession


class TestAccNorm(unittest.TestCase):
    def test_server_schema_and_booleans(self):
        raw = {
            "lights": {
                "beacon_on": 1, "landing_on": 0, "taxi_on": 1,
                "nav_on": 1, "strobe_on": 0, "logo_on": 1,
                "recognition_on": 1, "cabin_on": 0, "wing_on": 1,
            },
            "gear_down": 1,
            "spoilers_out": 0,
            "flaps_pct": 20,
            "on_ground": 1,
            "engines": {"1": {"on": 1}, "2": {"on": 0}},
        }
        out = FsdSession._norm_parts(raw)

        self.assertEqual(out["lights"], {
            "beacon_on": True, "landing_on": False, "taxi_on": True,
            "nav_on": True, "strobe_on": False, "logo_on": True,
        })
        self.assertIs(out["gear_down"], True)
        self.assertIs(out["spoilers_out"], False)
        self.assertIs(out["on_ground"], True)
        self.assertEqual(out["flaps_pct"], 20)
        self.assertIs(out["engines"]["1"]["on"], True)
        self.assertIs(out["engines"]["2"]["on"], False)

    def test_does_not_mutate(self):
        raw = {"lights": {"beacon_on": 1}}
        FsdSession._norm_parts(raw)
        self.assertEqual(raw, {"lights": {"beacon_on": 1}})

    def test_wire_shape_is_strict_whitelist(self):
        """ACC 只能发服务器白名单里的七个键（多一个整块被丢）。

        2026-11-30 站点实测反证了"再塞一份 config.aircraft.engines 副本能提高
        命中率"的旧结论：同服务器上 swift（livery `SWIFT_L1021A672M81002`）
        与其他 XFlySim 客户端 engines 全都有值，只有本机恒 null；逐键对照只
        差两个键 —— 我们多发了 `aircraft` 副本和 `throttle_ratio`。服务器严格
        解析，整条 ACC 被丢弃，`aircraft.engines` 自然永远 null。
        """
        cfg = {
            "lights": {"beacon_on": True, "wing_on": True},   # wing 该被裁掉
            "engines": {"1": {"on": True}, "2": {"on": False}},
            "gear_down": True,
            "flaps_pct": 25,
            "throttle_ratio": 0.4,                            # 非白名单键
        }
        out = FsdSession._acfg_swift_shape(cfg, engine_count=2)

        self.assertLessEqual(set(out), set(FsdSession.ACFG_CONFIG_KEYS))
        self.assertNotIn("aircraft", out)          # 旧副本：会让整条 ACC 被丢
        self.assertNotIn("throttle_ratio", out)
        # 2026-12-01 默认对齐 swift：对象形状 + on:true
        self.assertEqual(out["engines"],
                         {"1": {"on": True}, "2": {"on": True}})
        self.assertEqual(out["lights"],
                         {"strobe_on": False, "landing_on": False,
                          "taxi_on": False, "beacon_on": True,
                          "nav_on": False, "logo_on": False})

        # 原字典不被修改（send 端在 diff 之后才做形状变换）
        self.assertIn("throttle_ratio", cfg)
        self.assertNotIn("aircraft", cfg)

    def test_swift_mode_keeps_engine_objects(self):
        """swift_mode 下 engines 保持对象形状（on 由 force_on 默认统一为 true）。"""
        cfg = {
            "engines": {"1": {"on": True}, "2": {"on": False}},
            "lights": {"beacon_on": True},
            "flaps_pct": 25,
            "gear_down": True,
            "is_full_data": True,
        }
        out = FsdSession._acfg_swift_shape(cfg, engine_count=2,
                                           swift_mode=True)
        self.assertEqual(out["engines"],
                         {"1": {"on": True}, "2": {"on": True}})
        self.assertEqual(set(out), set(cfg) - {"is_full_data"})

    def test_acfg_swift_shape_synthesizes_engines(self):
        """桥没给 engines 时按台数补占位掩码 —— 全量与增量都要带。

        站点 `aircraft.engines` 唯一来源是 ACC 的 `config.engines`；任何一条
        ACC 缺键都可能把已存值冲成 null。
        ⚠️ 增量绝不能注入"全关"：调用方 `notify_aircraft_parts` 负责把上次
        已发的真实引擎状态填进增量，本函数只在调用方也没给时才用占位。
        """
        full = FsdSession._acfg_swift_shape({"lights": {"beacon_on": True},
                                             "is_full_data": True},
                                            engine_count=2)
        self.assertEqual(full["engines"],
                         {"1": {"on": True}, "2": {"on": True}})
        # 增量也必须带 engines
        for cfg in ({"lights": {"beacon_on": True}, "is_full_data": False},
                    {"lights": {"beacon_on": True}}):
            out = FsdSession._acfg_swift_shape(cfg, engine_count=2)
            self.assertEqual(out["engines"],
                             {"1": {"on": True}, "2": {"on": True}})
        # 调用方给了真实状态：值仍由 force_on 默认统一为 on:true
        real = {"1": {"on": True}, "2": {"on": False}}
        out = FsdSession._acfg_swift_shape({"engines": real}, engine_count=2)
        self.assertEqual(out["engines"],
                         {"1": {"on": True}, "2": {"on": True}})
        # 台数未知（0）时不伪造
        self.assertNotIn("engines",
                         FsdSession._acfg_swift_shape(
                             {"lights": {}, "is_full_data": True}))

    def test_acfg_targets_default_to_broadcast(self):
        """ACC 默认只发 `@94836`（与同服务器上 engines 有值的客户端一致）。

        2026-11-30 真机：`$CQ…:SERVER:ACC` 发得完全正确也换不来站点 engines，
        而 swift/vPilot 系客户端一律只发广播；SERVER 通道留作 A/B
        （`XFLYSIM_ACC_SERVER=1`），默认关。
        """
        fsd = FsdSession.__new__(FsdSession)
        fsd._acfg_server_ok = True
        self.assertEqual(fsd._acfg_targets(), ("@94836",))

        import xfly_client.fsd.session as session_mod
        old = session_mod.ACC_SEND_TO_SERVER
        session_mod.ACC_SEND_TO_SERVER = True
        try:
            # A/B 打开时 SERVER 在前：令牌不足也要先保住它
            self.assertEqual(fsd._acfg_targets(), ("SERVER", "@94836"))
            fsd._acfg_server_ok = False
            self.assertEqual(fsd._acfg_targets(), ("@94836",))
        finally:
            session_mod.ACC_SEND_TO_SERVER = old

    def test_engine_object_shape_ab(self):
        """形状开关 A/B：对象 vs 布尔（关掉 force_on 才能看出形状差异）。

        2026-12-01 起默认对象形状+on:true；本用例只验证开关本身仍生效。
        """
        import xfly_client.fsd.session as session_mod
        old_shape = session_mod.ACC_ENGINE_OBJECT_SHAPE
        old_force = session_mod.ACC_ENGINE_FORCE_ON
        cfg = {"engines": {"1": {"on": True}, "2": {"on": False}},
               "is_full_data": True}
        try:
            session_mod.ACC_ENGINE_FORCE_ON = False
            session_mod.ACC_ENGINE_OBJECT_SHAPE = False
            self.assertEqual(FsdSession._acfg_swift_shape(cfg)["engines"],
                             {"1": True, "2": False})
            session_mod.ACC_ENGINE_OBJECT_SHAPE = True
            self.assertEqual(FsdSession._acfg_swift_shape(cfg)["engines"],
                             {"1": {"on": True}, "2": {"on": False}})
        finally:
            session_mod.ACC_ENGINE_OBJECT_SHAPE = old_shape
            session_mod.ACC_ENGINE_FORCE_ON = old_force

    def test_acfg_targets_atis_ab(self):
        """XFLYSIM_ACC_ATIS=1 时追加采集器本人为 ACC 目标（默认关）。

        2026-11-30 20:28 现场：采集器只发 PIR 问 PI，从不问 ACC；对端
        engines 有值的客户端把 ACC 发成点对点。这是客户端侧最后一个
        尚未 A/B 过的变量，打开后同一份 ACC 也投递给采集器本人。
        """
        import xfly_client.fsd.session as session_mod
        fsd = FsdSession.__new__(FsdSession)
        fsd._acfg_server_ok = True
        old_atis = session_mod.ACC_SEND_TO_ATIS
        old_server = session_mod.ACC_SEND_TO_SERVER
        try:
            session_mod.ACC_SEND_TO_ATIS = False
            self.assertEqual(fsd._acfg_targets(), ("@94836",))

            session_mod.ACC_SEND_TO_ATIS = True
            self.assertEqual(fsd._acfg_targets(),
                             ("@94836", "atis_collector"))

            # 与 SERVER 通道可叠加，顺序 SERVER → 广播 → 采集器
            session_mod.ACC_SEND_TO_SERVER = True
            self.assertEqual(fsd._acfg_targets(),
                             ("SERVER", "@94836", "atis_collector"))
        finally:
            session_mod.ACC_SEND_TO_ATIS = old_atis
            session_mod.ACC_SEND_TO_SERVER = old_server

    def test_flatten_swift_acfg(self):
        """接收侧：swift 客户端的嵌套 engines / flapsDown 归一化为内部形状。"""
        swift_cfg = {
            "aircraft": {"icaoCode": "A388", "engineCount": 4,
                         "engines": {"1": {"on": True}, "2": {"on": True},
                                     "3": {"on": True}, "4": {"on": True}}},
            "flapsDown": 15,
            "gearDown": False,
            "lights": {"beacon": True, "nav": True},
        }
        out = FsdSession._flatten_swift_acfg(swift_cfg)

        self.assertEqual(out["engines"]["4"]["on"], True)
        self.assertEqual(out["flaps_pct"], 15)
        self.assertEqual(out["gearDown"], False)   # 别名由 from_raw 处理

        # 入参不被修改；顶层 engines 优先（自家客户端形状）
        self.assertNotIn("engines", swift_cfg)
        both = FsdSession._flatten_swift_acfg({
            "engines": {"1": {"on": False}},
            "aircraft": {"engines": {"1": {"on": True}}},
        })
        self.assertIs(both["engines"]["1"]["on"], False)

    def test_throttle_ratio_in_acc(self):
        """油门进 ACC（功能对等）：归一化后带 5% 量化值，随增量上报。"""
        raw = {
            "engines": {"1": {"on": 1}, "2": {"on": 1}},
            "throttle_ratio": 0.634,   # → 0.65（5% 量化）
        }
        out = FsdSession._norm_parts(raw)
        self.assertEqual(out["throttle_ratio"], 0.65)
        # 增量 diff 能看到油门变化（客户端 notify_aircraft_parts 的比较基准）
        prev = {"engines": {"1": {"on": True}, "2": {"on": True}},
                "lights": {}, "throttle_ratio": 0.6, "is_full_data": False}
        diff = {k: v for k, v in out.items() if prev.get(k) != v}
        self.assertEqual(diff, {"throttle_ratio": 0.65})

    def test_throttle_ratio_out_of_range(self):
        out = FsdSession._norm_parts({"throttle_ratio": 7.5})
        self.assertEqual(out["throttle_ratio"], 1.0)
        out = FsdSession._norm_parts({"throttle_ratio": -2})
        self.assertEqual(out["throttle_ratio"], 0.0)
        # 非法值（NaN/字符串）不产生该键
        out = FsdSession._norm_parts({"throttle_ratio": float("nan")})
        self.assertNotIn("throttle_ratio", out)


if __name__ == "__main__":
    unittest.main()
