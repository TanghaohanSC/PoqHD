/*
 * The engine's command line (development build only), for trying the story's
 * scripts without a saved game at each place.
 *
 * EasyRPG.dll carries out lines of text as it does the game's messages, by
 * ER_Explain(<the player's id>, <text>, <length>): "<command> <arguments>",
 * its makers' own among them, each for a person with rights enough (the
 * player has none):
 *
 *   goto <room's path>            there at once (秦殇/雁门关/ROOM/水井)
 *   where                         the room one is in
 *   flag [<name> [<value>]]       the player's quest flags: all, one, one set
 *   create <class's path>         an item or a character made here (秦殇/薛城/ITEM/大众软件,
 *                                 秦殇/主角/力士孔刚: the heroes are 秦殇/主角/<trade><name>)
 *   get <id> | drop <id>          an item here taken, one carried put down
 *   identify player <id> 99 0     an item the player has identified
 *   team <id> | dismiss <id>      somebody here joins the player's team, leaves it
 *   experience [<id>] <points>    experience given, with the levels it brings
 *   c_changeint [<id>] <attribute> <by>   an attribute changed by so much (Str, Money, HP...)
 *   inquiry <id>                  the talk with somebody here begun
 *   kill <id> 4                   somebody here killed
 *   godblessme /y | /n            the player can not be hurt
 *   objlist                       all there is, with the ids (#<number> stands for an id)
 *   attribute <id> | inventory [<id>]     all of an object, what somebody carries
 *   help [<command>]
 *
 * and one of our own, for what the engine has no command:
 *
 *   item <alias> [<level>]        an item of the tables made and taken (popsoft, langgu, longquanjian 9)
 *
 * A line is sent to the window of the class "PoqHD console" as WM_COPYDATA
 * (UTF-8; tools/console.ps1 does it). It is carried out by the game's thread
 * that speaks to the engine, within a second, as the player's, with the
 * makers' rights for that line only, and what the engine says to it is
 * written to the log.
 */
#pragma once

namespace dev::console
{

void init();

}
