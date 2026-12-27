"""Verify ai-workflow meta docs stay aligned with AGENTS.md and codebase (offline)."""

from __future__ import annotations

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WORKFLOW = ROOT / "ai-workflow"


def _read(path: Path) -> str:
    return path.read_text(encoding="utf-8")


def _agents_verification_commands() -> list[str]:
    text = _read(ROOT / "AGENTS.md")
    section = text.split("## Verification Commands", 1)[1]
    match = re.search(r"```powershell\r?\n(.*?)```", section, re.DOTALL)
    if match is None:
        raise AssertionError("AGENTS.md 缺少 Verification Commands 的 powershell 代码块")
    commands: list[str] = []
    for raw_line in match.group(1).splitlines():
        line = raw_line.strip()
        if line and not line.startswith("#"):
            commands.append(line)
    return commands


class TestAiWorkflowSync(unittest.TestCase):
    def test_memory_contains_all_agents_verification_commands(self) -> None:
        memory = _read(WORKFLOW / "MEMORY.md")
        commands = _agents_verification_commands()
        self.assertTrue(commands, "AGENTS.md Verification Commands 不应为空")
        missing = [cmd for cmd in commands if cmd not in memory]
        self.assertEqual(missing, [], f"MEMORY.md 缺少 AGENTS.md 中的验证命令: {missing}")

    def test_memory_stays_within_line_budget(self) -> None:
        line_count = len(_read(WORKFLOW / "MEMORY.md").splitlines())
        self.assertLessEqual(line_count, 100, f"MEMORY.md 超出 100 行上限: {line_count}")

    def test_workflow_versions_match(self) -> None:
        versions: dict[str, str] = {}
        for name in ("CORE.md", "STATES.md", "README.md"):
            first_line = _read(WORKFLOW / name).splitlines()[0]
            match = re.search(r"v\d+\.\d+", first_line)
            self.assertIsNotNone(match, f"{name} 首行缺少版本号")
            assert match is not None
            versions[name] = match.group(0)
        self.assertEqual(len(set(versions.values())), 1, f"版本号不一致: {versions}")

    def test_states_guard_tests_and_owners_exist(self) -> None:
        states = _read(WORKFLOW / "STATES.md")
        index_section = states.split("## 登记块", 1)[0]

        test_refs = re.findall(r"`(tests/[a-zA-Z0-9_]+\.py)(?:::[a-zA-Z0-9_*]+)?`", index_section)
        self.assertTrue(test_refs, "STATES.md 索引缺少守护测试引用")
        missing_tests = [rel for rel in test_refs if not (ROOT / rel).exists()]
        self.assertEqual(missing_tests, [], f"STATES.md 引用的守护测试不存在: {missing_tests}")

        owner_refs = re.findall(r"`((?:main|components)/[a-zA-Z0-9_./-]+\.[ch])`", index_section)
        self.assertTrue(owner_refs, "STATES.md 索引缺少状态所有者源码引用")
        missing_owners = [rel for rel in owner_refs if not (ROOT / rel).exists()]
        self.assertEqual(missing_owners, [], f"STATES.md 引用的状态所有者文件不存在: {missing_owners}")

    def test_specs_and_skills_active_spec_exists(self) -> None:
        specs_readme = ROOT / "specs" / "README.md"
        self.assertTrue(specs_readme.exists(), "缺少 specs/README.md 活跃版本索引")

        readme_text = _read(specs_readme)
        match = re.search(r"\*\*Active Spec\*\*:\s*\[[^\]]+\]\(([^)]+)\)", readme_text)
        self.assertIsNotNone(match, "specs/README.md 缺少 **Active Spec** 链接声明")
        assert match is not None

        active_spec_path = (specs_readme.parent / match.group(1)).resolve()
        self.assertTrue(active_spec_path.exists(), f"Active Spec 文件不存在: {active_spec_path}")
        active_spec_text = _read(active_spec_path)
        is_active = "**Status**: `Active`" in active_spec_text
        is_frozen = "**Status**: `Completed (Frozen)`" in active_spec_text
        self.assertTrue(
            is_active or is_frozen,
            f"Active Spec 顶部须标注 **Status**: `Active` 或 `Completed (Frozen)`: {active_spec_path}",
        )
        if is_frozen:
            unchecked = re.findall(r"^\s*-\s+\[\s\]\s+.+$", active_spec_text, re.MULTILINE)
            self.assertEqual(
                unchecked,
                [],
                f"Active Spec 标为 Completed (Frozen) 但仍有未完成项: {unchecked[:3]}",
            )

        for skill_name in ("plan-tasks", "review-code", "record-change"):
            skill_path = ROOT / ".agents" / "skills" / skill_name / "SKILL.md"
            self.assertTrue(skill_path.exists(), f"缺少 Skill: {skill_path.relative_to(ROOT)}")
            skill_text = _read(skill_path)
            self.assertTrue(
                skill_text.startswith("---\n") or skill_text.startswith("---\r\n"),
                f"{skill_path.relative_to(ROOT)} 缺少 YAML frontmatter 起始标记",
            )
            self.assertIn(
                f"name: {skill_name}",
                skill_text,
                f"{skill_path.relative_to(ROOT)} frontmatter 缺少匹配的 name: {skill_name}",
            )
            self.assertIn(
                "description:",
                skill_text,
                f"{skill_path.relative_to(ROOT)} frontmatter 缺少 description 字段",
            )

        agents_text = _read(ROOT / "AGENTS.md")
        for deferred_skill in ("plan-tasks", "review-code", "record-change"):
            self.assertIn(
                deferred_skill,
                agents_text,
                f"AGENTS.md 按需加载约束缺少 {deferred_skill} 声明",
            )

        # Single-source-of-truth guard: AGENTS.md / ai-workflow / skills must never hardcode
        # a versioned specs/vX.Y/tasks.md link (only specs/README.md owns Active Spec).
        no_hardcoded_ver_docs = [
            ROOT / "AGENTS.md",
            WORKFLOW / "CORE.md",
            WORKFLOW / "MEMORY.md",
            WORKFLOW / "README.md",
            *sorted((ROOT / ".agents" / "skills").rglob("SKILL.md")),
        ]
        for doc in no_hardcoded_ver_docs:
            leaked = re.findall(r"specs/v\d+\.\d+/(?:tasks|design)\.md", _read(doc))
            self.assertEqual(
                leaked,
                [],
                f"{doc.relative_to(ROOT)} 硬编码了具体版本 spec 路径 {leaked}，应统一指向 specs/README.md",
            )

    def test_workflow_referenced_components_and_c_symbols_exist(self) -> None:
        """Prevent false-green drift when code renames locks, queues, types, tasks, or components."""
        c_sources = [
            *sorted((ROOT / "main").rglob("*.[ch]")),
            *sorted((ROOT / "components").rglob("*.[ch]")),
        ]
        self.assertTrue(c_sources, "未找到 main/ 或 components/ 下的 C/H 源码")

        # Strip C block/line comments so retired names left only in historical comments still fail!
        comment_re = re.compile(r"/\*.*?\*/|//[^\n]*", re.DOTALL)
        live_code = "\n".join(comment_re.sub(" ", _read(p)) for p in c_sources)
        live_tokens = set(re.findall(r"\b[A-Za-z_][A-Za-z0-9_]*\b", live_code))

        guarded_docs = [
            ROOT / "AGENTS.md",
            WORKFLOW / "CORE.md",
            WORKFLOW / "MEMORY.md",
            WORKFLOW / "STATES.md",
            *sorted((ROOT / ".agents" / "skills").rglob("SKILL.md")),
        ]

        symbol_re = re.compile(
            r"\b(?:"
            r"s_[a-z0-9_]+_(?:mutex|lock|sem|queue|ring|cnt|desired|synced|seq)"
            r"|(?:cache_entry|syslog_entry|gateway_net_config|gateway_config|ble_prov|prov_txn|net_mqtt)[a-z0-9_]*_t"
            r"|(?:net_mqtt|edge_cache|edge_storage|edge_net_config|edge_ota|edge_seq|edge_syslog|edge_config"
            r"|cmd_auth|cmd_handler|ble_gateway|ble_prov|ble_notify|prov_txn|prov_worker|modbus"
            r"|gateway_ui|ui_screen|ui_bsp|ota_self_test|telemetry_service)_[a-z0-9_]+"
            r"|[a-z0-9_]+_task"
            r")\b(?![./])"
        )

        for doc in guarded_docs:
            text = _read(doc)
            if doc == WORKFLOW / "STATES.md":
                # Exclude the illustrative template block at the bottom of STATES.md
                text = text.split("## 登记模板", 1)[0]
            rel_doc = doc.relative_to(ROOT)

            # 1. Check explicit file/dir paths like main/foo.c, components/foo/bar.c, components/{a,b}
            for brace_match in re.finditer(r"`components/\{([^}]+)\}`", text):
                for comp in (c.strip() for c in brace_match.group(1).split(",") if c.strip()):
                    comp_dir = ROOT / "components" / comp
                    self.assertTrue(
                        comp_dir.is_dir(),
                        f"{rel_doc} 引用了不存在的组件目录: components/{comp}",
                    )
                # Ensure brace list stays complete against real components/ subdirectories
                listed = {c.strip() for c in brace_match.group(1).split(",") if c.strip()}
                actual = {
                    p.name
                    for p in (ROOT / "components").iterdir()
                    if p.is_dir() and (p / "CMakeLists.txt").exists()
                }
                self.assertEqual(
                    listed,
                    actual,
                    f"{rel_doc} 组件枚举与 components/ 实际组件集合不一致: diff={actual ^ listed}",
                )

            for path_ref in re.findall(r"`((?:main|components)/[A-Za-z0-9_./-]+)`", text):
                if "{" in path_ref or "..." in path_ref:
                    continue
                target = ROOT / path_ref.rstrip("/")
                self.assertTrue(
                    target.exists(),
                    f"{rel_doc} 引用了不存在的源码路径: {path_ref}",
                )

            # 2. Check backticked C identifiers against live (comment-stripped) firmware tokens
            for code_span in re.findall(r"`([^`\n]+)`", text):
                if "..." in code_span or "<" in code_span or "*" in code_span:
                    continue
                for sym in symbol_re.findall(code_span):
                    self.assertIn(
                        sym,
                        live_tokens,
                        f"{rel_doc} 引用了源码中已不存在（或仅残留于注释）的 C 符号: {sym}",
                    )

    def test_all_workflow_markdown_clean_of_control_chars(self) -> None:
        md_files = [
            ROOT / "AGENTS.md",
            ROOT / "docs" / "changes" / "README.md",
            *sorted(WORKFLOW.rglob("*.md")),
            *sorted((ROOT / "specs").rglob("*.md")),
            *sorted((ROOT / ".agents").rglob("*.md")),
        ]
        for path in md_files:
            text = _read(path)
            bad = [
                f"U+{ord(ch):04X}"
                for ch in text
                if ord(ch) < 32 and ch not in ("\n", "\r", "\t")
            ]
            self.assertEqual(bad, [], f"{path.relative_to(ROOT)} 含有控制字符: {bad}")


if __name__ == "__main__":
    unittest.main()
