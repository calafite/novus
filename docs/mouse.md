# Mouse

Mouse support is on by default (`set mouse false` turns it off). It needs a terminal that reports mouse events; only the left button and the wheel are used.

| Action | Effect |
|---|---|
| Click in text | Move the cursor there (Normal or Insert mode) |
| Alt-click | Add another cursor |
| Double-click (within 400 ms, same cell) | Select the word (Normal and Select mode) |
| Drag | Select. Dragging above or below the window scrolls one row per event. |
| Wheel | Scroll three rows in the window or tree under the pointer; moves the selection in a picker |
| Click a tab | Switch to that buffer |
| Click a tab's close mark | Close it. A modified buffer needs a second click: `unsaved changes: click the close mark again to discard them` |
| Click the diagnostics count in the status line | Open the diagnostics list |
| Click a file tree row | Focus the tree and open or toggle the entry ([File tree](file-tree.md)) |
| Click an item in a picker, prompt popup or completion popup | Select it; double-click accepts |
| Click a window's status row | Focus that window |
| Drag a vertical border or a window's status-row edge | Resize the windows |

Clicks that miss anything useful are ignored. If your terminal uses the mouse for its own selection, hold Shift (most terminals) to bypass Novus.
