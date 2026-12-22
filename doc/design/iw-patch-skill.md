下面是一个可直接作为 Agent Skill 使用的 `SKILL.md`（适用于 Claude Code、Cursor、Codex 等支持 `SKILL.md` 规范的 AI 工具，建议放在 `.claude/skills/fpatch/SKILL.md` 或项目对应 skills 目录下）。

内容完全按照你当前 `fpatch.c` 的精确词法/语义规则编写，并针对大模型最容易犯错的**“擅自重算行号”**和**“代码块额外缩进”**做了强约束。

```markdown
---
name: fpatch
description: Apply line-based edits (insert, replace, delete) to source files using the fpatch DSL and CLI (`fpatch -p <patch_file> -s <source_file>`). Use this skill whenever modifying existing source files via patch files instead of rewriting entire files.
---

# Source Patch DSL (`fpatch`)

Use `fpatch` to apply atomic, line-based edits to a source file without rewriting unchanged code.

## Workflow

1. **Inspect the target file with 1-based line numbers** (e.g., `nl -ba <source_file>`). Never guess line numbers.
2. **Write a patch file** (e.g., `/tmp/edit.patch`) using the Source Patch DSL.
3. **Apply the patch**:
   ```bash
   fpatch -p <patch_file> -s <source_file>
   ```
   - `-p <patch_file>`: Path to the DSL patch file.
   - `-s <source_file>`: Target source file. **`fpatch` edits `<source_file>` in-place** and prints the complete patched content to `stdout`.
   - On any syntax, range, or overlap error, `fpatch` aborts without modifying `<source_file>`.

---

## DSL Syntax

### File Wrapper (Optional for single-file `-s` mode)
```text
@patch(version='1.0', indexing=1, atomic=true)

file 'path/to/Target.java' <
  // operations...
>
```
- When using `fpatch -p <patch> -s <source>`, top-level operations without `file '...' < ... >` are also valid.
- Line comments `// ...` are allowed outside `<<< ... >>>` blocks.

### Operations

All line numbers are **1-based** and **inclusive**.

| Operation | Syntax | Meaning |
| :--- | :--- | :--- |
| **Insert at BOF** | `+ ^ <<< ... >>>` | Insert before line 1 (beginning of file). |
| **Insert at EOF** | `+ $ <<< ... >>>` | Append after the last line (end of file). |
| **Insert before line** | `+ ^N <<< ... >>>` | Insert immediately **before** line `N` (`1 <= N <= total + 1`). |
| **Insert after line** | `+ N$ <<< ... >>>` | Insert immediately **after** line `N` (`1 <= N <= total`). |
| **Replace single line** | `~ N <<< ... >>>` | Replace line `N` with new content. |
| **Replace line range** | `~ A..B <<< ... >>>` | Replace inclusive range `A` through `B` (`1 <= A <= B <= total`). |
| **Delete single line** | `- N` | Delete line `N`. |
| **Delete line range** | `- A..B` | Delete inclusive range `A` through `B`. |

### Content Blocks (`<<< ... >>>`)

**Multi-line block** (recommended):
```text
~ 10..12 <<<
  if (x == null) {
    return 0;
  }
>>>
```
- The newline immediately after `<<<` is consumed and not inserted.
- Closing `>>>` **must be on its own line** (only optional spaces/tabs and an optional `//` comment may appear on that line).
- Code lines containing `>>>` in the middle (e.g., `x >>> 1`) are safe and will not close the block.

**Single-line inline block**:
```text
+ 12$ <<<import java.util.List;>>>
```

---

## Critical Rules (Must Follow)

1. **Use ORIGINAL file line numbers for ALL operations**
   - Every line number in a patch refers to the **original file before any edits**.
   - `fpatch` automatically sorts and applies edits **bottom-to-top**.
   - **DO NOT** mentally shift later line numbers to compensate for earlier inserts or deletes.

2. **Keep indentation verbatim inside `<<< ... >>>`**
   - Leading spaces and tabs inside `<<< ... >>>` are copied **verbatim** into the target file.
   - **DO NOT** add extra indentation to align with surrounding DSL syntax; match the target file's exact indentation.

3. **Never overlap edit ranges**
   - Ranges `[A, B]` must be disjoint.
   - Do not insert inside a range being replaced or deleted (`A < N < B`).
   - If you need to modify and add lines in the same contiguous region, combine them into one `~ A..B <<< ... >>>` operation.

4. **Be explicit about blank lines**
   - Include any desired leading or trailing blank lines explicitly inside `<<< ... >>>`.
   - Use `- A..B` for deletion instead of `~ A..B` with an empty block.

---

## Example

Given `User.java` (original lines):
```text
 1: package app;
 2:
 3: public class User {
 4:   private String name;
 5:
 6:   public String getName() {
 7:     return name;
 8:   }
 9:
10:   public void deprecatedMethod() {
11:   }
12: }
```

Valid `update_user.patch`:
```text
@patch(version='1.0', indexing=1, atomic=true)

file 'User.java' <
  // Insert import after line 1
  + 1$ <<<

import java.util.Objects;
  >>>

  // Replace lines 6..8 (using original line numbers!)
  ~ 6..8 <<<
  public String getName() {
    return Objects.requireNonNullElse(name, "");
  }
  >>>

  // Delete lines 9..11 (using original line numbers!)
  - 9..11
>
```

Apply:
```bash
fpatch -p update_user.patch -s User.java
```

## Common Mistakes to Avoid

- **Wrong**: Adding 2 spaces inside `<<< ... >>>` to indent under `file < ... >` $\rightarrow$ corrupts target file indentation.
- **Wrong**: Shifting `- 9..11` to `- 11..13` because `+ 1$` added 2 lines $\rightarrow$ targets the wrong lines! Always use original line numbers.
- **Wrong**: Putting `>>>` at the end of the last code line in a multi-line block (e.g., `  } >>>`) $\rightarrow$ fails to close the block. Put `>>>` on its own line.
```