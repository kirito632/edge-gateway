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
        self.assertIn(
            "**Status**: `Active`",
            _read(active_spec_path),
            f"Active Spec 顶部未标注 **Status**: `Active`: {active_spec_path}",
        )

        for skill_name in ("plan-tasks", "record-change"):
            skill_path = ROOT / ".agents" / "skills" / skill_name / "SKILL.md"
            self.assertTrue(skill_path.exists(), f"缺少 Skill: {skill_path.relative_to(ROOT)}")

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
