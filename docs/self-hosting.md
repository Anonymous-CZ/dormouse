# 自建远控与设备切换

每个实例需要独立的 Supabase Auth、PostgreSQL 和 PostgREST。设备通过出站 HTTPS 拉取命令。浏览器仅需访问网页和实例 API。只有设备持有人启用并配对的设备才可接受其属主的命令。

## 准备测试实例

先在空实例应用 `cloud/supabase/migrations/`，按文件名升序执行。使用独立的测试账号与 Windows 测试账户。关闭公开注册，通过 Supabase Auth 的邀请功能创建两个用户。配置邀请回调使用该实例控制台的 HTTPS 地址。浏览器和 Windows 客户端只能使用允许公开的项目密钥，管理密钥留在服务端。

本地数据库开发环境需要 Docker 和 Supabase CLI。配置与迁移在 `cloud/supabase/`，在 `cloud/` 目录运行 `supabase start` 和 `supabase test db`（CLI 约定在当前目录的 `supabase/` 下找 config.toml 与 migrations/）。设备联调使用带有效 HTTPS 证书的测试实例。Windows 客户端从编译期配置读取实例，切换实例需要重新构建、关闭旧配对，再用新实例配对。

在 PowerShell 会话设置 `$env:VITE_SUPABASE_URL` 和 `$env:VITE_SUPABASE_KEY` 为该实例 HTTPS URL 和公开项目密钥，然后运行：

```powershell
npm --prefix cloud/web ci
npm --prefix cloud/web run build
npm --prefix cloud/web run dev
```

开发时打开终端显示的本地地址。部署静态控制台时，将 `cloud/web/dist/` 发布在自己的 HTTPS 站点。使用同一个实例为设备构建专用版本：

```powershell
cmake -S . -B build-paired -A x64 "-DHIBERNATE_CTL_SUPABASE_URL=$env:VITE_SUPABASE_URL" "-DHIBERNATE_CTL_SUPABASE_KEY=$env:VITE_SUPABASE_KEY"
cmake --build build-paired --config Release --target hibernate_ctl
```

## 验收一次配对

1. 用账号 A 登录网页，为设备生成限时一次性配对码并复制。
2. 在 Windows 客户端的配对入口读取剪贴板，确认允许该账号控制本机音量。确认 A 的设备列表出现该设备，账号 B 的设备列表为空。
3. 记录当前音量，提交一次不同的绝对音量值。核对网页记录中的命令 ID、本机实测音量和最后回执，随后恢复原音量。
4. 在回执前使测试设备短暂断网，恢复连接后观察同一条命令的结果。若界面等待超时，先刷新历史。已送达的动作需要核对状态后再决定是否重新发起。
5. 撤销绑定，再用原设备身份尝试获取命令。服务应拒绝该身份，重新认领后仅能看到新绑定的记录。

## 现有设备切换和恢复

先迁移一个自愿参与的测试设备。记录原程序版本、旧包校验值和原实例名称，将普通设置备份到本机受保护的位置。保留旧端的命令历史。暂停旧实例发给该设备的新命令，核清已领取但未回执的命令，撤销或等待其余命令过期。旧实例无法清空队列时，先关闭旧客户端的消费入口，并在回切前由维护者核清遗留记录。

停止旧客户端并解除旧绑定，再启动新客户端、启用新实例并重新认领。设备长期凭据和旧命令队列不随配置复制。按上一节完成两个账号的权限和回执检查后，再增加迁移设备数量。

需要回切时，先暂停新下发、核清在途命令、关闭新绑定，再使用已核对校验值的旧程序并按旧实例流程认领。对执行结果未知的命令，在设备端核对实际状态后记录结果。完成回切应能证明只有一个实例可以给该设备投递命令。

下载入口独立切换。保留旧下载链接、旧包及校验值。恢复旧站链接后重新下载并对比 SHA-256。已经更新的设备需要单独按上述设备步骤处理。
