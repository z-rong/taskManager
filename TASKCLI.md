# taskcli —— 键盘驱动的任务管理器（两个表格）

`taskcli` 是 `task_manager_gui.cpp` 的命令行版本：数据仍然存在同一个
`tasks.dat` 里，表格按 sqlite3 的 `.mode column` 方式排版（表头 + 虚线 +
按列对齐）。界面只有两个表格：

- **f：全量表格**，显示所有任务（未完成、已完成、延迟），带状态列；
- **l：未完成表格**，只显示未完成的任务。

启动后默认进入 `l` 表格并选中第一行，用 `↑`/`↓` 移动，`f`/`l` 切换表格，
`q` 退出。

```
Task Manager   tasks.dat                                  filter: all (31)  delay: 1  sort: created asc

  Status  ID  Description                                 Created Time         Finished Time
  ------  --  ------------------------------------------  -------------------  -------------------
  [ ]     34  ohscrcpy: fix avcodec encoder dynamic frame 2026-10-14 19:49:45
> [-]     35  k3: usb microphone checkout bug             2026-10-14 19:50:06
  [✓]     36  k3: system time version do not change ...   2026-10-15 20:33:54  2026-10-15 21:01:24

f:all  l:open  i:new  enter:detail  del  b:reopen  ←/→:sort  q:quit
```

（选中行在终端里是反色显示，并用 `>` 标出。）

## 构建

```bat
g++ -std=c++17 -O2 -static -o taskcli.exe taskcli.cpp
```

## 启动与退出

```bat
taskcli.exe                    rem 打开当前目录的 tasks.dat
taskcli.exe D:\backup\tasks.dat
taskcli.exe -f D:\backup\tasks.dat
taskcli.exe --filter all       rem 启动时进入 f（全量）表格；默认 open（l）
```

- `q` 或 `Ctrl+C`：退出（所有修改都已即时写入 `tasks.dat`；详情页会先保存备注）。
- 没有交互终端时（管道/重定向/CI），打印当前表格后退出，不会进入 TUI。

## 键位

| 按键 | 作用 |
| --- | --- |
| `f` | 全量表格：所有任务（未完成、已完成、延迟） |
| `l` | 未完成表格：只显示未完成的任务 |
| `↑` / `↓` | 移动选中行（两个表格都可以） |
| `i` | 新建任务：输入文字后 `Enter` 添加，`Esc` 取消 |
| `Enter` | 编辑选中任务的备注（`Esc` 保存并返回） |
| `Delete` | 删除选中任务 |
| `b` | 在 f 表格中：把任务回退到未完成（`c` 也可作为别名） |
| `d` | 在 l 表格中：把任务标记为完成 |
| `t` | 在 l 表格中：把任务标记为延迟（`[-]`） |
| `←` / `→` | 在 f 表格中：按创建时间 / 完成时间排序；再按一次反转升降序 |
| `Esc` | 备注编辑页：保存并返回列表 |
| `q` | 退出 |

原有的 `h` 键和“只看已完成”的表格已删除；已完成任务请到 `f` 表格查看。

## f：全量表格

- 列：`Status / ID / Description / Created Time / Finished Time`。
- 状态列：
  - `[ ]` 未完成
  - `[✓]` 已完成
  - `[-]` 延迟
- 默认按文件中的原始顺序显示；按 `←` 改为按创建时间排序，按 `→` 改为按
  完成时间排序。再按同一个方向键反转升序/降序。标题右侧显示
  `sort: created asc` 之类的当前排序。
- 排序只影响显示，不写回文件。

## l：未完成表格

- 列：`Description / Created Time`。
- 只显示未完成任务；已完成和延迟的任务不会出现在这里。
- `d`：标记完成（写入完成时间，任务离开 l，在 f 里显示 `[✓]`）。
- `t`：标记延迟（任务离开 l，在 f 里显示 `[-]`，完成时间为空）。

## 延迟与回退

- 在 l 里按 `t`：任务延迟，从 l 消失，在 f 里显示 `[-]`。
- 在 f 里选中延迟任务按 `b`：回退到未完成，重新出现在 l，状态变回 `[ ]`。
- 在 f 里选中已完成任务按 `b`：同样回退到未完成（完成时间清空）。
- 在 f 里对已经是未完成的任务按 `b`：提示 `Task is already uncompleted!`。
- 延迟任务没有完成时间；完成时间列留空。

延迟状态用“已完成但没有完成时间”（`completed = 1`、`completedTime = 0`）
表示，没有增加任何文件字段，所以 GUI 仍然能正常读写：

- GUI 里会显示为已勾选、完成时间为空；
- 用 GUI 保存后延迟状态保留（字段不变）；
- GUI 仍只有两种状态，看不到 `[-]` 标记。

## 新建任务

按 `i` 进入输入行：

```
New task: 修复启动崩溃
```

- `Enter`：添加；空内容提示 `Error: Task description cannot be empty`；
- `Esc`：取消，回到表格；
- 添加成功后停留在当前表格（在 f 里就留在 f，在 l 里就留在 l），并选中新任务；
- 新任务总是未完成状态，所以两个表格里都能看到。

## 备注（详情页）

在表格里选中任务按 `Enter`，直接编辑备注：

```
修复启动崩溃
id 37   [ ] open   created 2026-10-22 15:21:25
--------------------------------------------------------------------------------
复现：冷启动偶发崩溃
根因：初始化顺序问题
```

- `Enter` 换行；`Backspace`/`Delete` 删除；`←`/`→` 按字符移动；
  `↑`/`↓` 在折行后的显示行之间移动；`Home`/`End` 行首行尾。
- `Esc` 保存并回到表格；`Ctrl+C` 也会先保存再退出。
- 备注按窗口宽度自动折行，光标保持在可见区域。

## 消息

底部状态行沿用 GUI 的提示文案，例如：

- `Task added successfully!`
- `Task marked as completed!` / `Task is already completed!`
- `Task marked as uncompleted!` / `Task is already uncompleted!`
- `Task marked as delayed!`
- `Task deleted!`
- `Sorted by created time (ascending).` / `Sorted by finished time (descending).`
- `Error: Please select a task to delete`
- `Error: Task description cannot be empty`

## 非交互输出

标准输入/输出不是终端时，打印当前表格后退出：

```bat
taskcli.exe tasks.dat --filter all > tasks.txt
taskcli.exe --filter open | more
```

`--filter` 只接受 `all` 和 `open`（默认 `open`）。

## 与 GUI 共用 tasks.dat

- 二进制格式与 `task_manager_gui.cpp` 完全一致：
  `count, nextId, hasNotes`，之后是每条任务的
  `id, completed, createdTime, completedTime, description, notes`。
- 每条修改写临时文件后原子替换 `tasks.dat`，中途退出不会写坏原文件。
- `nextId` 会保留，删除过的 id 不会重新分配。
- 两个程序都会在启动时读取文件、修改时立即写回。请不要让 GUI 和 taskcli
  同时修改同一份文件：GUI 之后保存会用它内存里的副本覆盖命令行做的修改。
  先退出 GUI（或重新打开）即可。

## 限制

- 需要支持 ANSI 转义序列的终端：Windows Terminal / Windows 10+ 的 conhost；
  MSYS2 的 mintty 这类通过管道连接的终端也能工作（终端尺寸取 `COLUMNS`/`LINES`，
  没有时按 80×24）；Linux、macOS 的普通终端使用 termios。
- 终端至少 40 列 × 10 行，否则只显示 “Terminal too small”。
- 只有 f、l 两个表格；排序只在 f 中可用。
- 不支持搜索、导入导出；`tasks.dat` 仍然是 GUI 的数据文件。
- 退出码：`0` 正常；参数错误或数据库损坏时为 `1`。
