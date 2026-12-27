#pragma once

// SQUIROLL_UI_TEST=<folder>: walk the menus from outside, in a hidden run.
// Every line added to <folder>\cmd.txt is one step:
//   key <DIK code, decimal>   press that key for a few frames
//   hold <DIK code> <frames>
//   type <text>               into an open text box
//   wait <frames>
//   shot <name>               save the picture on screen as <folder>\<name>.bmp
// Does nothing in a normal run.
namespace ui_test {
void install();
}
