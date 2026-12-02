# 全国对讲部署与恢复

本文适用于 Ubuntu 或 Debian VPS。示例使用公网 IPv4、域名 `mqtt.liqihr.com`、SSH 别名 `china-vps`，以及部署目录 `/opt/talker/Nationwide`。从空服务器部署和无备份重装均可使用本流程。

无备份恢复时，需要重建 EMQX 账号、设备分组、API 密钥和管理台密码。可以沿用原设备 ID 和分组名，两台设备要重新填写各自的 MQTT 密码。服务器恢复本身无需重烧设备固件。

## 1. 配置 SSH 免密登录

先通过云厂商的网页控制台进入 VPS。在 **Windows PowerShell** 中读取已有公钥。没有密钥时再生成一对。

```powershell
$key = Join-Path $env:USERPROFILE '.ssh\id_ed25519'
if (-not (Test-Path -LiteralPath $key)) {
    New-Item -ItemType Directory -Force (Split-Path -Parent $key) | Out-Null
    ssh-keygen -t ed25519 -f $key
}
ssh-keygen -y -f $key
```

在 **VPS 网页控制台**以准备登录的 Linux 用户执行下面的命令。把上一步输出的整行 `ssh-ed25519 ...` 公钥另起一行粘贴进 `authorized_keys`。公钥末尾的备注可保留。私钥留在 Windows。

```bash
install -d -m 0700 "$HOME/.ssh"
touch "$HOME/.ssh/authorized_keys"
chmod 0600 "$HOME/.ssh/authorized_keys"
nano "$HOME/.ssh/authorized_keys"
ssh-keygen -lf /etc/ssh/ssh_host_ed25519_key.pub
```

更新 Windows 的 `%USERPROFILE%\.ssh\config`。示例沿用 `root`，如果镜像使用 `ubuntu` 或 `debian`，把 `User` 改为安装公钥的那个用户。

```sshconfig
Host china-vps
    HostName VPS_公网_IPv4
    User root
    Port 22
    IdentityFile ~/.ssh/id_ed25519
    IdentitiesOnly yes
```

重装后如提示主机密钥变化，先在云控制台核对新指纹，再用 `ssh-keygen -R "VPS_公网_IPv4"` 清除报错对应的旧记录。首次连接时核对提示中的指纹，再接受新主机密钥。用下面的第二条命令确认登录过程无需输入服务器密码。

```powershell
ssh china-vps hostname
ssh -o BatchMode=yes -o ConnectTimeout=6 china-vps hostname
```

如果私钥设置了口令，可在管理员 PowerShell 中执行 `Set-Service ssh-agent -StartupType Automatic` 和 `Start-Service ssh-agent`，再以日常登录的 Windows 用户运行 `ssh-add "$key"`。如果还要关闭服务器的 SSH 密码登录，先保留云控制台会话，从另一个窗口确认密钥可用，再校验 SSH 配置并重载。 [Ubuntu OpenSSH 文档](https://ubuntu.com/server/docs/service-openssh/) · [Windows OpenSSH 密钥管理](https://learn.microsoft.com/windows-server/administration/openssh/openssh_keymanagement)

## 2. 配置 DNS 和防火墙

将域名的 A 记录指向 VPS 公网 IPv4。若 VPS 只部署 IPv4，删除指向旧机器的 AAAA 记录。使用 Cloudflare DNS 时将该记录设为「仅 DNS」，使设备能直连 MQTT 和 UDP 端口。

| 端口 | 服务 | 入站范围 |
| --- | --- | --- |
| `22/tcp` | SSH | 优先只允许管理来源 IP |
| `80/tcp` | Let's Encrypt HTTP-01 证书申请和续期 | 公网 |
| `443/tcp` | Nginx HTTPS 管理台 | 公网 |
| `1883/tcp` | 设备 MQTT 注册 | 设备所在网络 |
| `40100/udp` | 语音和 UDP 探测 | 设备所在网络 |
| `18083/tcp` | EMQX Dashboard | 仅 VPS 本机，通过 SSH 转发访问 |
| `18085/tcp` | Talker 管理台后端 | 仅 VPS 本机，Nginx 转发至此 |
| `18084/tcp` | Talker 管理台容器内部端口 | 容器内部，由本机 18085 转发 |

在云防火墙或安全组中配置公网端口。若启用了系统防火墙，也要放通 SSH 和 Nginx 的公网端口。Docker 发布端口可能绕过 UFW 的常规规则，所以 MQTT 和 UDP 的入站范围要在云防火墙上控制。当前 MQTT 连接使用明文传输，HTTPS 保护管理台。 [Docker 防火墙文档](https://docs.docker.com/engine/network/packet-filtering-firewalls/)

## 3. 安装依赖和下载代码

以下命令在 **VPS** 以 `root` 执行。普通用户登录后可先运行 `sudo -i`。

```bash
apt-get update
apt-get install -y ca-certificates curl git python3 nginx certbot nano

. /etc/os-release
case "$ID" in
  ubuntu|debian) ;;
  *) echo "此安装命令仅适用于 Ubuntu 或 Debian"; exit 1 ;;
esac

install -m 0755 -d /etc/apt/keyrings
curl -fsSL "https://download.docker.com/linux/$ID/gpg" -o /etc/apt/keyrings/docker.asc
chmod a+r /etc/apt/keyrings/docker.asc

cat > /etc/apt/sources.list.d/docker.sources <<EOF
Types: deb
URIs: https://download.docker.com/linux/$ID
Suites: ${UBUNTU_CODENAME:-$VERSION_CODENAME}
Components: stable
Architectures: $(dpkg --print-architecture)
Signed-By: /etc/apt/keyrings/docker.asc
EOF

apt-get update
apt-get install -y docker-ce docker-ce-cli containerd.io docker-buildx-plugin docker-compose-plugin
systemctl enable --now docker
docker compose version
```

项目需要 Docker Compose 2.24 或更新版本。 [Docker Ubuntu 安装文档](https://docs.docker.com/engine/install/ubuntu/) · [Docker Debian 安装文档](https://docs.docker.com/engine/install/debian/)

```bash
git clone --branch main https://github.com/CaryLover/ESP32-Half-duplex-walkie-talkie.git /opt/talker
cd /opt/talker/Nationwide
```

如果 VPS 无法拉取 GitHub，可在持有最新代码的 Windows 仓库中执行以下命令，将 Git 里的部署文件传过去。

```powershell
$archive = Join-Path $env:TEMP 'talker-deploy.tar'
git archive --format=tar "--output=$archive" HEAD Nationwide
scp "$archive" china-vps:/tmp/talker-deploy.tar
ssh china-vps 'install -d /opt/talker && tar -xf /tmp/talker-deploy.tar -C /opt/talker'
```

## 4. 初始化 EMQX 和中继

首次部署时执行下面的命令。把 `Passport` 和 `Watcher` 换成实际设备 ID，区分大小写。两台设备要能互通，就用相同的组名 `home`。

```bash
cd /opt/talker/Nationwide
umask 077
python3 provision.py Passport:home Watcher:home
install -d -m 0700 -o 65534 -g 65534 runtime/state

docker compose -f compose.yaml -f compose.bootstrap.yaml up -d --wait emqx
docker compose up -d --build --wait
docker compose ps
docker compose logs --tail=80 emqx relay
```

应看到 EMQX 正常启动，以及中继输出 `Subscribed to EMQX device uplinks`。设备和内部账号 `_relay` 的初始密码在 `runtime/users.csv`，按机密文件保管。带 `compose.bootstrap.yaml` 的命令只用于初始化空的 EMQX 卷，日常启动使用普通 Compose 命令。后续添加设备在 Talker 管理台操作。 [项目配置说明](Nationwide/README.md)

## 5. 配置 Talker 管理台

在 Windows PowerShell 启动 SSH 转发并保持窗口运行。

```powershell
ssh -N -o ExitOnForwardFailure=yes -L 127.0.0.1:18083:127.0.0.1:18083 china-vps
```

打开 [EMQX Dashboard](http://127.0.0.1:18083/)，首次用 `admin` / `public` 登录并更换密码。进入「系统 → API 密钥」创建专用密钥，保存 API Key 和 Secret。如果界面提供角色选择，使用有认证用户管理和客户端查询权限的角色。 [EMQX API 文档](https://docs.emqx.com/en/emqx/latest/guides/api.html)

在 VPS 生成 Talker 管理台的独立密码。命令要求两次输入一致，密码至少 6 个字符。

```bash
cd /opt/talker/Nationwide
umask 077
python3 relay/admin.py --hash-password > runtime/admin.env
chmod 0600 runtime/admin.env
nano runtime/admin.env
```

保留脚本生成的 `TALKER_ADMIN_PASSWORD_HASH` 和两侧单引号，再添加下列四项。将示例中的 Key 和 Secret 替换为刚创建的值。

```dotenv
TALKER_ADMIN_USER=admin
TALKER_EMQX_KEY='替换为API Key'
TALKER_EMQX_SECRET='替换为API Secret'
TALKER_ADMIN_PUBLIC_HOST=mqtt.liqihr.com
```

在 `/opt/talker/Nationwide/.env` 中设置公网 MQTT、UDP 以及本机管理台后端端口。

```dotenv
TALKER_MQTT_BIND=0.0.0.0
TALKER_UDP_BIND=0.0.0.0
TALKER_ADMIN_LOCAL_PORT=18085
```

当前仓库的后端默认要求公网请求带 `:18084`。本流程使用 HTTPS 默认端口 443，浏览器发送的 `Host` 为域名。在 VPS 上编辑 `relay/admin.py`，如果还存在下列代码：

```python
self.public_authority = f"{public_host}:{PUBLIC_PORT}" if public_host else None
```

改为下列代码，并删掉原来的 `PUBLIC_PORT = 18084`。

```python
self.public_authority = public_host or None
```

在重建管理台前完成这项修改。它是部署副本上的本地改动，更新部署代码后应复核。Compose 继续将 VPS 的 `127.0.0.1:18085` 映射到容器的 `18084`。

```bash
docker compose --profile admin up -d --build --wait
docker compose --profile admin ps
curl -fsS -o /dev/null -w 'Admin HTTP %{http_code}\n' http://127.0.0.1:18085/
```

返回 `Admin HTTP 200` 后继续。管理台右上角可修改 Talker 密码。

## 6. 申请证书并启用 Nginx HTTPS 443

先配置证书验证站点。HTTP-01 需要域名解析到本机，且公网可以访问 `80/tcp`。如果已有匹配该域名且有效的证书，可以直接安装 HTTPS 配置。 [Let's Encrypt 验证方式](https://letsencrypt.org/docs/challenge-types/) · [Certbot 文档](https://eff-certbot.readthedocs.io/en/stable/using.html)

```bash
install -d -m 0755 /var/www/letsencrypt
cat > /etc/nginx/conf.d/talker-acme.conf <<'EOF'
server {
    listen 80;
    server_name mqtt.liqihr.com;

    location ^~ /.well-known/acme-challenge/ {
        root /var/www/letsencrypt;
        try_files $uri =404;
    }

    location / { return 404; }
}
EOF

systemctl enable --now nginx
nginx -t && systemctl reload nginx
certbot certonly --webroot -w /var/www/letsencrypt \
  --cert-name mqtt.liqihr.com -d mqtt.liqihr.com
```

证书签发成功后，从仓库模板生成服务器配置，将对外端口改为 HTTPS 默认的 **443**。若使用其他域名，应同步修改 `server_name`、证书路径及 `TALKER_ADMIN_PUBLIC_HOST`。

```bash
cd /opt/talker/Nationwide
sed 's/listen 18084 ssl;/listen 443 ssl;/' deploy/nginx-admin.conf \
  > /etc/nginx/conf.d/talker-admin.conf
nginx -t && systemctl reload nginx
ss -ltnp 'sport = :443'

curl -fsS -o /dev/null -w 'HTTPS %{http_code}\n' \
  --resolve mqtt.liqihr.com:443:127.0.0.1 \
  https://mqtt.liqihr.com/
```

应看到 `nginx` 监听 443，并返回 `HTTPS 200`。如果正在从 18084 迁移，确认外网可登录 [Talker 管理台](https://mqtt.liqihr.com/) 后，再关闭旧的公网 `18084/tcp` 规则。 [Nginx 校验和重载文档](https://nginx.org/en/docs/switches.html)

设置证书续期后的 Nginx 重载。

```bash
install -d -m 0755 /etc/letsencrypt/renewal-hooks/deploy
cat > /etc/letsencrypt/renewal-hooks/deploy/reload-nginx <<'EOF'
#!/bin/sh
nginx -t && systemctl reload nginx
EOF
chmod 0755 /etc/letsencrypt/renewal-hooks/deploy/reload-nginx
systemctl enable --now certbot.timer
certbot renew --dry-run
```

## 7. 重新配置设备并验收

1. 进入 FoloToy 和 Watcher 的「WIFI设置」或「远程对讲 → 手机设置」。手机连接设备显示的 `TALKER-xxxxxx` 热点，密码是 `88888888`，在浏览器打开 [http://192.168.4.1/](http://192.168.4.1/)。
2. 保留或填写家庭 Wi‑Fi 配置，远程对讲填中继地址 `mqtt.liqihr.com`、注册端口 `1883`、语音端口 `40100`、DNS `114.114.114.114`，以及该设备的 MQTT 用户名和新密码。两台设备使用相同的对讲频道。
3. 分别让两台设备连接不同网络，确认它们都显示绿色中继图标和「远距」。轮流按 PTT 测试双向收音，然后核对中继状态。

```bash
cd /opt/talker/Nationwide
docker compose logs --tail=30 -f relay
```

两台设备同时在线时，应看到两条 `Device registered`。下一轮统计应显示 `Sessions=2 ready=2`，双向测试后 `forwarded_frames` 应增加。

| 现象 | 检查项 |
| --- | --- |
| `docker ps` 显示 `127.0.0.1:18085->18084/tcp` | 这是本机到容器的映射。用 `ss -ltnp 'sport = :443'` 查看 Nginx。 |
| Nginx 校验通过但 443 没有监听 | 检查实际载入的 `talker-admin.conf`，监听行应是 `listen 443 ssl;`，重载后再核对。 |
| 本机 HTTPS 返回 403 | 核对 `TALKER_ADMIN_PUBLIC_HOST`、后端 `public_authority`、Nginx 传递的 `Host` 和 `X-Forwarded-Proto`，确认修改后已重建 admin。 |
| 本机 HTTPS 返回 200，外网无法访问 | 核对公网上的 DNS 解析，以及云防火墙的 `443/tcp`。 |
| EMQX 报 `authentication_failure` | 检查设备账号是否启用，用户名大小写和新密码是否正确。 |
| 已注册但 `ready` 一直少于 2 | 核对设备语音端口、Docker 发布地址、云防火墙的 `40100/udp`，并确认设备都处于远距模式。 |

## 8. 日常运维和备份

```bash
cd /opt/talker/Nationwide
docker compose --profile admin ps
docker compose logs --tail=100 relay emqx admin
docker compose --profile admin up -d --build --wait
```

将 `.env`、`runtime/`、EMQX 的 `emqx-data` 数据卷、Nginx 配置和证书配置加密备份到 VPS 之外。SQLite 中的设备记录和 EMQX 中的真实账号应在同一次备份中保存。可在短暂停止写入的维护窗口备份，或使用 SQLite 在线备份 API 取得一致快照。保留相同的 Compose 项目名和 EMQX 节点名，方便将来恢复原数据卷。 [项目备份和恢复说明](Nationwide/README.md#备份与回退)
