# 版本发布流程

以 v0.545.0 的实际发布为准整理的完整流程。提交信息 / 标签 / 签名规范见
[`git_commit_convention.md`](git_commit_convention.md)。

> 耗时命令（全量编译、回归、release.sh）一律后台执行并轮询日志：
> `nohup ./xxx.sh > /tmp/xxx.log 2>&1 &`，然后 `tail /tmp/xxx.log`。

## 0. 前置：回归全绿

```bash
source env.sh
./test-debug.sh          # debug 全量回归
./test-release.sh        # release 全量回归
./test-asan.sh           # ASan 全量回归
./build-std-koala-examples.sh   # libs/std + libs/koala 全量编译与测试
```

## 1. 提升版本号并提交

版本号唯一来源是 `CMakeLists.txt` 开头三行：

```cmake
set(KOALA_VERSION_MAJOR 0)
set(KOALA_VERSION_MINOR 545)
set(KOALA_VERSION_PATCH 0)
```

只改这三行，单独提交：`release: v0.545.0`。

> ⚠️ **`sys.version` 陷阱**：`libs/std/dist/std/sys.klc` 里的 `sys.version` 是
> **编译期烘焙**的版本号。提升版本后若不重建库，安装的新 koala 与旧 `.klc` 版本
> 不一致，wombat 的 `same_toolchain()` 恒为 false → 每次全量重编、
> `wombat/test/test_build.kl` 失败。改版本号后务必重跑
> `./build-std-koala-examples.sh`（release.sh 内部会用新编译器重建，tarball 不受影响，
> 受影响的是本地开发安装）。

## 2. 打包：`./release.sh`

脚本在仓库内完成全部工作（不安装、不触碰仓库外目录）：

1. release 构建编译器 + 运行时（`-march=native`，产物要求 CPU 支持本机指令集，
   发布 notes 里注明 AVX2 等要求）；
2. 用新编译器 bootstrap std 及 wombat 依赖；
3. 组装安装树 `build/release/package/koala-X.Y/`（bin / lib / include / bash-completion）；
4. 用组装出的工具链 `wombat build std && wombat build koala`，产物入包；
5. 自检：RPATH 可重定位、脱离 `KOALA_PATH`/`LD_LIBRARY_PATH` 的 koala 与 koalac
   全管线检查、`wombat test std && wombat test koala`；
6. 打出 `build/koala-<version>-linux-x86_64.tar.gz`。

## 3. 校验和

```bash
cd build
sha256sum koala-0.545.0-linux-x86_64.tar.gz > koala-0.545.0-linux-x86_64.tar.gz.sha256
sha256sum -c koala-0.545.0-linux-x86_64.tar.gz.sha256   # 必须 OK
```

## 4. 英文 Release Notes

沿用上一版（v0.529.0 起）的模板，章节固定：

```
## Koala X.Y.Z
Install package for Linux x86_64.
### Install          # 解压 + PATH + hello 冒烟
### Verify           # sha256sum 命令 + Expected 值 + .sha256 附件说明
### Shell completion # wombat bash 补全安装
### Requirements     # Linux x86_64、glibc、CPU 指令集（-march=native）
### Changes          # 自上一 tag 以来的变更摘要（git log vPREV..HEAD 提炼）
### Full Changelog   # https://github.com/zhuguangxiang/koala-lang/compare/vPREV...vNEW
```

## 5. 提交、打标签、推送（维护者执行）

```bash
git commit -S -m "release: v0.545.0"     # 若第 1 步尚未提交
git tag -s v0.545.0 -m "Koala 0.545.0"
git push origin <branch>
git push origin v0.545.0
```

## 6. 发布到 GitHub

前提：`gh` 已登录且有 repo 权限（`gh auth status`）。

```bash
gh release create v0.545.0 \
    build/koala-0.545.0-linux-x86_64.tar.gz \
    build/koala-0.545.0-linux-x86_64.tar.gz.sha256 \
    --title "Koala 0.545.0" \
    --notes-file /tmp/RELEASE_NOTES_v0.545.0.md \
    --verify-tag
```

## 7. 发布后核验

```bash
gh release list                          # 新版应为 Latest
gh release view v0.545.0                 # 资产齐全、notes 正确
gh api repos/zhuguangxiang/koala-lang/releases/tags/v0.545.0 \
    --jq '.assets[] | "\(.name) \(.size) \(.digest)"'
```

- 资产 `size` 与本地文件一致；
- GitHub 服务端 `digest`（`sha256:...`）与本地 sha256 **完全一致**。

> 注意：`gh issue view` 在开启 Projects(classic) 的仓库会报 GraphQL 错，
> 查 issue 用 `gh api repos/.../issues/N` 代替；网络抖动时 gh 命令可能超时，
> 同样建议后台执行 + 轮询。

## 8. 收尾

- issue 镜像与发布独立，流程见 `issues/issues.summary.md` 页首「发布到 GitHub（镜像）」。
- 发布提交之外的遗留改动（工具、文档）单独按提交规范入库，不混入 `release:` 提交。

## 附录：本地开发安装（install-debug.sh / install-release.sh）

两个脚本把工具链安装到 `~/.local/lib/koala-X.Y/`（稳定符号链接 `koala` 指向它）。
**包安装由 wombat 驱动，CMake 不再安装包**：

1. `cmake --build . --target install` 只安装编译器、运行时与头文件；
2. 脚本随后用刚装好的工具链执行
   `wombat build std && wombat install std && wombat build koala && wombat install koala`，
   `.klc` 与 native 库落入 `lib/{std,koala}/`；
3. 期间 `KOALA_PATH` 临时指向源码 dist，保证首次安装时 wombat 自身的 import
   也能解析；`wombat build` 会先重建旧版本工具链产出的 dist。

`wombat install` 幂等：重复运行输出 `0 installed, N up to date`，不重复拷贝。
