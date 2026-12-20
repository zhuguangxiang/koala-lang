# Git 提交规范

本仓库采用 [Conventional Commits](https://www.conventionalcommits.org/) 风格的提交信息，
版本发布流程见 [`release_process.md`](release_process.md)。

## 提交信息格式

```
<type>: <subject>

[可选正文：说明动机、实现要点、影响范围，约 72 列换行]
```

- **subject 用英文**，小写开头、祈使语气、结尾不加句号，一行说清改了什么。
- 涉及本地 issue 时在 subject 或正文里引用编号，如 `(#158)`（对应 `issues/issue-158.md`）。
- 一次提交只做一件事；版本号提升单独提交（`release: vX.Y.Z`），不与功能混在一起。

## type 类型

| type | 含义 | 仓库实例 |
|------|------|----------|
| `feat` | 新功能（用户可感知） | `feat: pdb-style built-in source debugger (koala --debug)` |
| `fix` | 修 bug | `fix: kldb for-loop phantom stop + -g-gated lineinfo` |
| `perf` | 性能优化（不改行为） | `perf: cache str hash code; add bottom-condition-loop OSR test` |
| `refactor` | 重构（不改行为的代码调整） | `refactor: unify coroutine runtime under co/ with kl_m_/kl_p_/kl_g_ APIs` |
| `build` | 构建系统 / 打包 / 依赖 | `build: make binaries relocatable via $ORIGIN RPATH, ship wombat completion` |
| `test` | 只增改测试 | — |
| `docs` | 纯文档改动 | — |
| `chore` | 仓库维护杂务：工具脚本、配置、流程文档等 | `chore: mirror issues/ to GitHub Issues (publish tool + mapping + workflow)` |
| `release` | 版本发布（版本号提升） | `release: v0.545.0` |

边界不必拘泥：新增工具脚本可用 `chore` 也可用 `feat`，以主体意图为准。

## 提交前检查

```bash
git status --short          # 确认改动清单
git --no-pager diff         # 逐块过一遍未暂存改动
git --no-pager diff --cached
```

- **只 add 本次意图内的文件**，不要用 `git add .` / `git add -A`：
  工作区常有临时脚本（如 `test2.kl`）、日志、构建产物，不得入库。
- `build/`、`libs/*/dist/` 等构建产物不提交。
- 提交后跑相关回归（`./test-debug.sh` 等），发布前跑全量（见发布流程文档）。

## 签名（SSH signing）

本仓库使用 **SSH 签名**（不用 GPG）。一次性配置：

```bash
git config gpg.format ssh
git config user.signingkey ~/.ssh/id_ed25519.pub
```

- 签名提交：`git commit -S -m "..."`；签名标签：`git tag -s vX.Y.Z -m "Koala X.Y.Z"`。
- **GitHub「Verified」徽章**：需把同一公钥在 GitHub → Settings → SSH and GPG keys
  以 **Signing Key** 类型添加（只加成 Authentication Key 不生效）。
- 本地验签（可选）：

```bash
echo "$(git config user.email) $(cat ~/.ssh/id_ed25519.pub)" >> ~/.ssh/allowed_signers
git config gpg.ssh.allowedSignersFile ~/.ssh/allowed_signers
git tag -v vX.Y.Z
```

## 标签与推送

- 标签命名 `vX.Y.Z`，与 `CMakeLists.txt` 的 `KOALA_VERSION_*` 一致；
  用 **附注标签**（`git tag -s`，历史遗留的 v0.529.0 是轻量标签，不再沿用），
  message 固定 `Koala X.Y.Z`。
- 分支与标签分别显式推送：

```bash
git push origin <branch>
git push origin vX.Y.Z
```

> 协作约定：AI 助手对 git 只做只读操作（status / diff / log / tag 查询等），
> add / commit / tag / push 一律由维护者本人执行。