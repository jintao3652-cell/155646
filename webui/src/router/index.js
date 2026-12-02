import { createRouter, createWebHashHistory } from "vue-router";

// pywebview 以 file:// 加载构建产物，HTML5 history 模式会抛 SecurityError，
// 必须使用 hash 模式（如 #/main、#/log）才能兼容。
const router = createRouter({
  history: createWebHashHistory(),
  routes: [
    {
      path: "/",
      redirect: "/main",
    },
    {
      path: "/main",
      name: "main",
      components: {
        screen: () => import("../components/Screen/Main.vue"),
      },
    },
    {
      path: "/settings/account",
      name: "account",
      components: {
        screen: () => import("../components/Screen/Settings/Account.vue"),
      },
    },
    {
      path: "/settings/login_info",
      name: "login_info",
      components: {
        screen: () => import("../components/Screen/Settings/LoginInfo.vue"),
      },
    },
    {
      path: "/settings/server",
      name: "server",
      components: {
        screen: () => import("../components/Screen/Settings/Server.vue"),
      },
    },
    {
      path: "/settings/language",
      name: "language",
      components: {
        screen: () => import("../components/Screen/Settings/Language.vue"),
      },
    },
    {
      path: "/settings",
      name: "settings",
      components: {
        screen: () => import("../components/Screen/Settings.vue"),
      },
    },
    {
      path: "/log",
      name: "log",
      components: {
        screen: () => import("../components/Screen/Log.vue"),
      },
    },
    {
      // 文字消息屏：与机组/管制员互发 FSD 文字消息（由 CNS 面板 ATC 灯切入）
      path: "/messages",
      name: "messages",
      components: {
        screen: () => import("../components/Screen/Messages.vue"),
      },
    },
    {
      // 客户端整包在线更新（检查/下载/校验/拉起助手重启）
      path: "/update",
      name: "update",
      components: {
        screen: () => import("../components/Screen/Update.vue"),
      },
    },
    {
      path: "/atc",
      name: "atc",
      components: {
        screen: () => import("../components/Screen/Online/AtcList.vue"),
      },
    },
    {
      path: "/pilots",
      name: "pilots",
      components: {
        screen: () => import("../components/Screen/Online/PilotList.vue"),
      },
    },
    {
      path: "/:pathMatch(.*)*",
      redirect: "/main",
    },
  ],
});

export default router;
