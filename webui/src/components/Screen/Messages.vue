<script setup>
  /* 文字消息屏：与机组 / 管制员互发 FSD 文字消息。
   * 数据全部复用 store：msgs 为收发记录，sendMsg 统一处理「呼号私聊 / @频率」。
   * 在线 ATC / 机组列表来自后端 get_atc_list / get_pilot_list，点击呼号即填入收件人。
   * 由 CNS 面板 ATC 灯切入，替代原先的在线列表落点。 */
  import { nextTick, onBeforeUnmount, onMounted, ref, watch } from 'vue'
  import { useI18n } from 'vue-i18n'
  import { store, sendMsg, clearNewMsg } from '../../store.js'
  import router from '@/router'
  import ScreenButton from '@/components/RMP/ScreenButton.vue'

  const { t } = useI18n()
  const msgBar = ref()
  const tab = ref('atc')          // atc / pilots：在线联系人分组
  const contacts = ref([])
  let timer = null

  // 新消息到达时滚到底部
  watch(() => store.msgs.length, async () => {
    await nextTick()
    if (msgBar.value) msgBar.value.setScrollTop(msgBar.value.wrapRef.scrollHeight)
  })

  async function refresh() {
    try {
      contacts.value = tab.value === 'atc'
        ? (await store.api.get_atc_list()) || []
        : (await store.api.get_pilot_list()) || []
    } catch (e) { /* 桥接瞬时错误忽略 */ }
  }

  function switchTab(v) {
    if (tab.value === v) return
    tab.value = v
    refresh()
  }

  function pick(callsign) {
    store.msgTo = callsign
    store.newMsg = false
  }

  onMounted(() => {
    clearNewMsg()
    refresh()
    timer = setInterval(refresh, 1500)
  })
  onBeforeUnmount(() => { if (timer) clearInterval(timer) })
</script>

<template>
  <el-row :gutter="10">
    <el-col :span="2" class="screen-left-button">
      <ScreenButton direction="right"></ScreenButton>
      <ScreenButton direction="right"></ScreenButton>
      <ScreenButton direction="right"></ScreenButton>
      <ScreenButton direction="right" :onClick="() => router.back()"></ScreenButton>
    </el-col>
    <el-col :span="20">
      <div class="lcd msg-lcd">
        <div class="lcd-head">
          <span>{{ t('msg.title') }}</span>
          <span class="lcd-sub">{{ t('msg.onlineContacts') }} · {{ contacts.length }}</span>
        </div>
        <div class="msg-body">
          <!-- 在线联系人：点击呼号填入收件人 -->
          <div class="contact-pane">
            <div class="contact-tabs">
              <button type="button" :class="['ctab', { on: tab === 'atc' }]" @click="switchTab('atc')">
                {{ t('cns.atc') }}
              </button>
              <button type="button" :class="['ctab', { on: tab === 'pilots' }]" @click="switchTab('pilots')">
                {{ t('lcd.lblPilots') }}
              </button>
            </div>
            <el-scrollbar class="contact-scroll">
              <div v-if="!contacts.length" class="contact-empty">{{ t('msg.noContacts') }}</div>
              <button v-for="c in contacts" :key="c.callsign" type="button" class="contact"
                      :class="{ picked: store.msgTo === c.callsign }" @click="pick(c.callsign)">
                <span class="c-cs">{{ c.callsign }}</span>
                <span class="c-meta">{{ tab === 'atc' ? (c.frequency || c.facility) : (c.aircraft || '') }}</span>
              </button>
            </el-scrollbar>
          </div>

          <!-- 消息记录 + 发送框 -->
          <div class="chat-pane">
            <el-scrollbar ref="msgBar" class="msg-scroll">
              <div v-if="!store.msgs.length" class="msg-empty">{{ t('msg.empty') }}</div>
              <div v-for="(m, i) in store.msgs" :key="i" :class="['msg-line', m.sent ? 'sent' : 'in']">
                <span class="m-from">{{ m.from }}</span>
                <span class="m-text">{{ m.text }}</span>
              </div>
            </el-scrollbar>
            <div class="msg-compose">
              <el-input v-model="store.msgTo" :placeholder="t('msg.toPlaceholder')" size="small"
                        class="compose-to" />
              <el-input v-model="store.msgText" :placeholder="t('msg.textPlaceholder')" size="small"
                        class="compose-text" @keydown.enter="sendMsg" />
              <el-button type="primary" size="small" @click="sendMsg">{{ t('msg.send') }}</el-button>
            </div>
          </div>
        </div>
      </div>
    </el-col>
    <el-col :span="2" class="screen-right-button">
      <ScreenButton direction="left"></ScreenButton>
      <ScreenButton direction="left"></ScreenButton>
      <ScreenButton direction="left"></ScreenButton>
      <ScreenButton direction="left"></ScreenButton>
    </el-col>
  </el-row>
</template>

<style scoped>
  .msg-lcd {
    display: flex;
    flex-direction: column;
    height: 220px;
    box-sizing: border-box;
  }

  .msg-body {
    display: flex;
    flex: 1 1 auto;
    min-height: 0;
    gap: 8px;
  }

  /* 左侧在线联系人 */
  .contact-pane {
    display: flex;
    flex-direction: column;
    flex: 0 0 34%;
    min-width: 0;
    border-right: 1px solid var(--led-green-dim);
    padding-right: 6px;
  }

  .contact-tabs {
    display: flex;
    gap: 4px;
    margin-bottom: 4px;
  }

  .ctab {
    flex: 1 1 0;
    min-width: 0;
    background: transparent;
    border: 1px solid #12404f;
    border-radius: 2px;
    color: var(--led-green-dim);
    font-family: var(--mono);
    font-size: 10px;
    padding: 2px 0;
    cursor: pointer;
  }

  .ctab.on {
    color: #fff;
    border-color: var(--led-cyan);
    text-shadow: 0 0 6px rgba(79, 216, 255, 0.8);
  }

  .contact-scroll {
    flex: 1 1 auto;
    min-height: 0;
  }

  .contact {
    display: flex;
    justify-content: space-between;
    gap: 4px;
    width: 100%;
    text-align: left;
    background: transparent;
    border: none;
    color: var(--led-cyan);
    font-family: var(--mono);
    font-size: 10px;
    line-height: 1.7;
    padding: 0 2px;
    cursor: pointer;
    min-width: 0;
  }

  .contact .c-cs { flex: 0 0 auto; }
  .contact .c-meta {
    flex: 1 1 auto;
    min-width: 0;
    text-align: right;
    overflow: hidden;
    white-space: nowrap;
    text-overflow: ellipsis;
    opacity: 0.75;
  }

  .contact:hover { color: #fff; }
  .contact.picked { color: var(--led-amber); font-weight: bold; }

  .contact-empty,
  .msg-empty {
    font-size: 10px;
    color: var(--led-green-dim);
    padding: 4px 2px;
  }

  /* 右侧消息记录 + 发送框 */
  .chat-pane {
    display: flex;
    flex-direction: column;
    flex: 1 1 auto;
    min-width: 0;
  }

  .msg-scroll {
    flex: 1 1 auto;
    min-height: 0;
    border-bottom: 1px solid #fff;
  }

  .msg-line {
    font-family: var(--mono);
    font-size: 11px;
    line-height: 1.6;
    color: var(--dim);
    word-break: break-all;
    padding: 1px 2px;
  }

  .msg-line .m-from { margin-right: 6px; font-weight: bold; }
  .msg-line.in .m-from { color: var(--accent); }
  .msg-line.sent .m-from { color: var(--warn); }

  .msg-compose {
    display: flex;
    gap: 4px;
    padding-top: 5px;
    align-items: center;
  }

  .msg-compose .compose-to { flex: 0 0 32%; }
  .msg-compose .compose-text { flex: 1 1 auto; }
</style>
