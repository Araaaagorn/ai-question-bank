# Linux x86-64 发行构建

部署人员请直接使用压缩包中的 [部署指引](docs/deployment.md) 和 [使用指引](docs/user-guide.md)。本页供发行维护者使用，不进入安装包。

## 构建

在干净的 Ubuntu 22.04 x86-64 工作树内构建，使用 Python 3.10、Node.js 24 和配套 npm。除运行库外，准备 build-essential、binutils、libmicrohttpd-dev、libcurl4-openssl-dev、libsqlite3-dev、libssl-dev 和 libargon2-dev。新系统编译的二进制可能依赖更新的 glibc，需在目标系统重新验证。

完整发行需在仓库外准备经检查的 `01-install.mp4`、`02-usage.mp4` 两个录屏文件。可从同一版已验证归档的 docs 中取回。流程变化时重新用独立站点录制，遮盖口令与密钥，核对指引与章节。发布前同步修改 build.py、指引和视频中的版本号。不要把工作目录、构建缓存或录屏素材打进归档。

```bash
make release VIDEOS=/absolute/path/to/videos
cd release-output
pkg=ai-question-bank-1.0.0-rc.2-linux-x86_64
sha256sum -c "$pkg.tar.gz.sha256" &&
tar -xzf "$pkg.tar.gz" &&
python3 -B ../release/test_package.py "$pkg"
```

构建器按允许清单收集独立后端、凭据检查程序、单文件 AI 服务、网页依赖、运维脚本、许可证和四项用户资料。归档外的 SHA-256 用于传输核对。清单记录归档内逐文件摘要。发布渠道应另外保护校验文件的真实性。

## 验收

仓库顶层执行以下命令可在没有视频素材时做 CI 验收。预览目录不会生成可发布的归档。验收使用临时站点和随机凭证，需要本地回环端口及伪终端，不调用外部模型。局域网验收需准备 Nginx、iproute2 和本机私有 IPv4 地址。若运行环境跳过局域网用例，发行前请在满足条件的机器上补测。

```bash
make -C ai-service install release
make -C server test-release
preview="$(mktemp -d)/package"
python3 -B release/build.py --preview "$preview"
python3 -B release/test_package.py "$preview"
```

另按仓库贡献规范执行常规回归。验证默认仅本机、指定地址局域网和停服切换。在另一台允许的电脑上检查首页、登录和健康接口，确认未允许的来源无法访问，内部路径、AI 和查重服务没有对外开放。升级前后用独立测试实例核验原访问方式、账号、题库、试卷和教师凭据，检查自动快照与恢复后的旧会话失效。部署、恢复与升级不得直接操作开发库。
