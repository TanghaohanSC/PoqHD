/*
 * Multiplayer, whose service is closed.
 *
 * The multiplayer button asks the publisher's server whether multiplayer is
 * activated for this machine (UIWndEx.dll ordinal 7: an HTTP request with the
 * machine's MAC address, made on the window's thread). The answer was always
 * "no", after many seconds in which the window stopped answering. It is now
 * "no" at once, and nothing is sent; the game shows its own "not open yet"
 * message as before.
 *
 * UIWndEx_CreateDlg (ordinal 1, called at start up) opens
 * Res\MutliPlayer\cdk_moive.avi in an animation control of the multiplayer
 * dialog, which maps the whole 206 MB file for the rest of the session, in
 * the game's 32 bit address space. The dialog is shown only when the check
 * says yes, which it no longer does: the file is closed right after the
 * dialog is made.
 */
#pragma once

namespace multiplayer
{

void init();

}
