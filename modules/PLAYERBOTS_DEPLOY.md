# mod-playerbots Docker 部署流程（80 级纯战场补位版）

本文档适用于本仓库（`azerothcore-wotlk` 自用版）的 Docker 部署环境。Core 层适配、`mod-wob-bootstrap` 无头 Bot 过滤、`docker-compose.yml`（`./modules` 挂载 + `AC_PLAYERBOTS_DATABASE_INFO` + MySQL 写盘优化）均已合并进主分支。

---

## 1. 备份数据库并拉取最新代码

在服务器上的 `azerothcore-wotlk` 根目录执行：

```bash
cd /path/to/azerothcore-wotlk

# 备份现有库
docker exec ac-database sh -c \
  'mysqldump -uroot -p"$MYSQL_ROOT_PASSWORD" --databases acore_auth acore_characters acore_world' \
  > backup-pre-playerbots-$(date +%F).sql

# 拉取最新代码（含 core 适配、docker-compose.yml、conf/dist/playerbots.conf）
git pull origin master
```

---

## 2. 克隆 `mod-playerbots` 模块

```bash
git clone https://github.com/mod-playerbots/mod-playerbots.git --branch=master modules/mod-playerbots
# 锁死与当前核心基线配套的提交，避免拉到依赖新版核心接口的提交导致编译报错
git -C modules/mod-playerbots checkout b7425db68d1704f5630de7ade62395b6551fd643
```

注意事项：
- 目录名**必须包含 `mod-playerbots`**（`modules/CMakeLists.txt` 按此匹配并注入 `-DMOD_PLAYERBOTS`）。
- 服务端 DBC **必须为 `enUS`**（官方 `ac-client-data-init` 下载的默认就是 `enUS`，客户端语言不受影响）。

---

## 3. 重新构建并启动容器

```bash
docker compose up -d --build
```

说明：
- `ac-database` 会以 `--performance-schema=OFF --skip-log-bin --transaction-isolation=READ-COMMITTED` 重启（显著降低 Bot 跑起来后的 MySQL 磁盘 IO）。
- `ac-worldserver` 已挂载 `./modules:/azerothcore/modules:ro` 并配置 `AC_PLAYERBOTS_DATABASE_INFO`，首次启动会自动创建 `acore_playerbots` 库并导入基础表结构与初始化 Bot 账号（首次启动可能需要几分钟，属正常现象）。
- **如果编译前遇到 `ninja: error: manifest 'build.ninja' still dirty after 100 tries`**：
  ```bash
  find modules -exec touch -h {} +
  docker compose up -d --build
  ```
- **如果日志提示缺少 `acore_characters` / `acore_world` 中的 playerbots 表**（正常情况下 `ac-db-import` 会自动导）：
  ```bash
  cp modules/mod-playerbots/data/sql/characters/base/*.sql data/sql/custom/db_characters/
  cp modules/mod-playerbots/data/sql/world/base/*.sql data/sql/custom/db_world/
  docker compose up -d ac-db-import
  ```

---

## 4. 覆盖机器人配置并调整 `worldserver.conf`

### 4.1 复制 80 级纯战场预设配置

```bash
mkdir -p env/dist/etc/modules
cp conf/dist/playerbots.conf env/dist/etc/modules/playerbots.conf
# 顺手补齐 mod_wob_bootstrap.conf，避免初始化 Bot 时日志刷缺失配置警告
cp modules/mod-wob-bootstrap/conf/mod_wob_bootstrap.conf.dist env/dist/etc/modules/mod_wob_bootstrap.conf
```

该预设已配好以下核心行为（如需微调，直接改 `env/dist/etc/modules/playerbots.conf`）：
- **人数**：`MinRandomBots = 70` / `MaxRandomBots = 70`（联盟/部落各 35，兼顾共享双核性能与奥山 35v35 规模）。
- **无人不上线**：`DisabledWithoutRealPlayer = 1`（真人上线 30 秒后 Bot 才登，全下线 300 秒后退）。
- **等级与装备**：全员锁定 80 级，紫装（`RandomGearQualityLimit = 4`），装等上限 264（可按需改为 `258` / `290` / `0`）。
- **纯真人触发战场**：`RandomBotJoinBG = 1` + `RandomBotAutoJoinBG = 0`（绝不开全机器人场，仅在真人排战场时按缺口补满），战场内禁用 `MoveSplinePath` 以保证控制技能生效；同时已针对共享双核关闭 `FastReactInBG`（设为 `0`）并将 `ReactDelay` 调至 `200`、`RandomBotUpdateInterval` 调至 `30`。
- **集中达拉然待机**：`RandomBotMaps = 571`、`ProbTeleToBankers = 1.0` 且仅保留 `TeleToDalaranWeight = 1`，避免机器人分散到四块大陆野外格子吃内存。
- **关闭杂项**：已关掉随机本（LFG）、公会、交易、邮件、闲聊、野外 RPG、自动传送练级和竞技场战队。

### 4.2 调整 `env/dist/etc/worldserver.conf`

编辑宿主机 `env/dist/etc/worldserver.conf`：
1. 共享双核保持默认 `MapUpdate.Threads = 1` 即可，无需调高（多核机器再按核数减 2 调至 4～6）：
   ```ini
   MapUpdate.Threads = 1
   ```
2. （可选）如需独立的 `Playerbots.log`，在日志配置区补上两行：
   ```ini
   Appender.Playerbots=2,5,0,Playerbots.log,w
   Logger.playerbots=5,Console Playerbots
   ```

### 4.3 重启 `ac-worldserver` 使配置生效

```bash
docker restart ac-worldserver
```

---

## 5. 验证与日常运维

### 验证启动与运行
```bash
# 1. 检查容器状态
docker ps

# 2. 检查 playerbots 加载与建库日志（无报错即正常）
docker logs ac-worldserver 2>&1 | grep -iE "playerbot|acore_playerbots" | tail -n 50
```
进入游戏后验证：
1. 真人角色登录约 30 秒后，观察在线列表/控制台是否有 80 级随机机器人陆续上线。
2. 真人排一个 80 级战场（如奥山/战歌/阿拉希），等待 35 秒左右（`BgCheckTimer` 周期），机器人应自动排队补满并开场；没有真人排队时不应出现全机器人战场。

### 常用维护操作
- **将已分散在野外的存量机器人统一拉回达拉然**：在 `ac-worldserver` 控制台执行：
  ```text
  .playerbots rndbot tele
  ```
- **修改了等级/装等上限后刷新存量机器人**：在 `ac-worldserver` 控制台执行：
  ```text
  .playerbots rndbot init
  ```
- **临时关闭机器人**（不重建镜像）：把 `env/dist/etc/modules/playerbots.conf` 中 `Playerbots.Enabled = 0`，然后 `docker restart ac-worldserver`。
- **更新 `mod-playerbots`**：
  ```bash
  git -C modules/mod-playerbots pull
  docker compose up -d --build
  ```
- **（可选）重跑 mmaps 启用 50° 陡坡避让**：旧的 mmaps 文件不含 `NAV_GROUND_STEEP` 标记，不重跑也能正常启动和打战场；若发现 Bot 在山坡频繁卡点，再按需用 `ac-tools` 重新生成 mmaps。
