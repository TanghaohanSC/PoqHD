#include "game/texts.hpp"

#include "base/log.hpp"
#include "base/patch.hpp"
#include "base/text.hpp"
#include "game/engine.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <deque>
#include <ranges>
#include <span>
#include <vector>

namespace texts
{

namespace
{

using u32 = std::uint32_t;

/*
 * Characters of a text that are wrong and what was meant, as they are read
 * here; the game's texts are GBK. Every place of them in the text is
 * corrected.
 */
struct InFile
{
    std::string_view file;
    int number;                 /* the text's, in the file */
    std::string_view wrong, right;
};

struct InEngine
{
    DWORD address;              /* the string's, from EasyRPG.dll's base */
    std::string_view wrong, right;
};

/* by file, then by number: a text's corrections follow each other */
constexpr InFile in_files[] = {
    { "UI.dlg", 13, "赢政", "嬴政" }, { "UI.dlg", 14, "必需", "必须" }, { "UI.dlg", 14, "无法抑止住对家的向往", "无法抑止对家的向往" },
    { "UI.dlg", 15, "赢秦", "嬴秦" }, { "UI.dlg", 22, "正象", "正像" }, { "UI.dlg", 23, "勃颈", "脖颈" }, { "UI.dlg", 23, "玉诀", "玉玦" },
    { "UI.dlg", 37, "当事到临头", "事到临头" }, { "UI.dlg", 65, "赢秦", "嬴秦" }, { "UI.dlg", 2034, "鱼杆", "鱼竿" },
    { "name.dlg", 528, "鱼杆", "鱼竿" },
    { "EasyRPG.dlg", 1103, "盯著", "盯着" }, { "EasyRPG.dlg", 1226, "不之所以", "不知所以" }, { "EasyRPG.dlg", 7045, "波波", "汩汩" },
    { "PTalk.dlg", 17, "那里是什么公子", "哪里是什么公子" }, { "PTalk.dlg", 47, "很象", "很像" }, { "PTalk.dlg", 136, "好象", "好像" },
    { "PTalk.dlg", 214, "好象", "好像" }, { "PTalk.dlg", 252, "赢政", "嬴政" }, { "PTalk.dlg", 263, "戏水镇", "戏水村" },
    { "PTalk.dlg", 270, "好象", "好像" }, { "PTalk.dlg", 278, "好象", "好像" }, { "PTalk.dlg", 286, "好象", "好像" },
    { "PTalk.dlg", 314, "不得以", "不得已" }, { "PTalk.dlg", 318, "勒求于民", "勒索于民" }, { "PTalk.dlg", 330, "赢政", "嬴政" },
    { "PTalk.dlg", 339, "好象", "好像" }, { "PTalk.dlg", 366, "那只封我", "那就只封我" }, { "PTalk.dlg", 371, "好象", "好像" },
    { "PTalk.dlg", 392, "一旨奏折", "一纸奏折" }, { "PTalk.dlg", 400, "好象", "好像" }, { "PTalk.dlg", 406, "好象", "好像" },
    { "PTalk.dlg", 595, "想不道", "想不到" }, { "PTalk.dlg", 669, "就对你就更加不利", "就对你更加不利" },
    { "PTalk.dlg", 676, "折磨着他？", "折磨着他。" }, { "PTalk.dlg", 689, "好象", "好像" }, { "PTalk.dlg", 888, "好象", "好像" },
    { "PTalk.dlg", 897, "赢政", "嬴政" }, { "PTalk.dlg", 907, "赢氏", "嬴氏" }, { "PTalk.dlg", 944, "罗嗦", "啰嗦" },
    { "PTalk.dlg", 946, "我那里还有什么家", "我哪里还有什么家" },
    { "info9.dlg", 0, "籍此", "借此" }, { "info9.dlg", 0, "一旨诏书", "一纸诏书" }, { "info9.dlg", 5, "病厣", "病魇" },
    { "info9.dlg", 5, "骠悍", "剽悍" }, { "info9.dlg", 8, "眼见被村庄被焚", "眼见村庄被焚" }, { "info9.dlg", 9, "彭村", "彭城" },
    { "info9.dlg", 12, "化装成他一个", "化装成一个" }, { "info9.dlg", 13, "路径此地", "路经此地" }, { "info9.dlg", 14, "扶苏的开始了", "扶苏开始了" },
    { "info9.dlg", 14, "做为", "作为" }, { "info9.dlg", 15, "得到的权利", "得到的权力" }, { "info9.dlg", 16, "终于到寻找", "终于寻找到" },
    { "info9.dlg", 37, "查敌", "察敌" }, { "info9.dlg", 58, "摧苔", "摧残" }, { "info9.dlg", 103, "籍此", "借此" },
    { "info9.dlg", 207, "产于在", "产于" }, { "info9.dlg", 208, "象石", "像石" }, { "info9.dlg", 216, "莹辙", "莹澈" },
    { "info9.dlg", 220, "虎晴", "虎睛" }, { "info9.dlg", 225, "最珍惜的", "最珍稀的" }, { "info9.dlg", 602, "含盖", "涵盖" },
    { "info9.dlg", 609, "战国是流传", "战国时流传" }, { "info9.dlg", 612, "证侯", "证候" }, { "info9.dlg", 802, "色于制品", "色干制品" },
    { "info9.dlg", 811, "很象", "很像" }, { "info9.dlg", 814, "含糖份", "含糖分" }, { "info9.dlg", 816, "造形", "造型" },
    { "info9.dlg", 1009, "吞日刀", "吞日斩" }, { "info9.dlg", 1011, "刈鹿刀", "刈鹿刃" }, { "info9.dlg", 1021, "至极至", "至极" },
    { "info9.dlg", 1066, "以抱智伯", "以报智伯" }, { "info9.dlg", 1075, "韩衰候", "韩哀侯" }, { "info9.dlg", 1100, "做为", "作为" },
    { "info9.dlg", 1105, "做为", "作为" }, { "info9.dlg", 1108, "后翌", "后羿" }, { "info9.dlg", 1109, "候到援军到来", "待到援军到来" },
    { "info9.dlg", 1118, "龙衫树", "龙杉树" }, { "info9.dlg", 1124, "锥装", "锥状" }, { "info9.dlg", 1127, "后翌", "后羿" },
    { "info9.dlg", 1134, "孔雀胆粹过", "孔雀胆淬过" }, { "info9.dlg", 1137, "工共氏", "共工氏" }, { "info9.dlg", 1139, "顾名月影", "故名月影" },
    { "info9.dlg", 1205, "轻易会被", "轻易被" }, { "info9.dlg", 1224, "禹谷", "禺谷" }, { "info9.dlg", 1226, "神龙遍尝", "神农遍尝" },
    { "info9.dlg", 1307, "象豹", "像豹" }, { "info9.dlg", 1311, "骰上", "骹上" }, { "info9.dlg", 1313, "现时军队", "当时军队" },
    { "info9.dlg", 1314, "春期时期", "春秋时期" }, { "info9.dlg", 1316, "长越一尺", "长逾一尺" }, { "info9.dlg", 1326, "殷本记", "殷本纪" },
    { "info9.dlg", 1329, "共公", "共工" }, { "info9.dlg", 1330, "殷本记", "殷本纪" }, { "info9.dlg", 1425, "都居破坏性", "都具破坏性" },
    { "info9.dlg", 1426, "尖刺的原锤", "尖刺的圆锤" }, { "info9.dlg", 1501, "源自在", "源自" }, { "info9.dlg", 1526, "卓鹿", "涿鹿" },
    { "info9.dlg", 1527, "卓鹿", "涿鹿" }, { "info9.dlg", 1534, "赢政", "嬴政" }, { "info9.dlg", 1534, "赐给上有功将军", "赐给有功将军" },
    { "info9.dlg", 1537, "卓鹿", "涿鹿" }, { "info9.dlg", 1538, "卓鹿", "涿鹿" }, { "info9.dlg", 1551, "英招战炮", "英招战袍" },
    { "info9.dlg", 1552, "赢政", "嬴政" }, { "info9.dlg", 1553, "好象", "好像" }, { "info9.dlg", 1554, "驾御", "驾驭" },
    { "info9.dlg", 1600, "不惜", "不借" }, { "info9.dlg", 1600, "小履也", "小屦也" }, { "info9.dlg", 1600, "人各有之", "人各自有" },
    { "info9.dlg", 1615, "壁玉", "碧玉" }, { "info9.dlg", 1647, "发先", "发现" }, { "info9.dlg", 2027, "可多有奇人异士", "可常有奇人异士" },
    { "info9.dlg", 2033, "公子府", "太子府" }, { "info9.dlg", 2034, "势比登天", "难比登天" }, { "info9.dlg", 2059, "驾御", "驾驭" },
    { "info9.dlg", 2062, "鱼杆", "鱼竿" }, { "info9.dlg", 2066, "分辩", "分辨" }, { "info9.dlg", 2068, "分辩", "分辨" },
    { "info9.dlg", 3009, "有者得天独厚", "有着得天独厚" },
};

/* by address: a string's corrections follow each other */
constexpr InEngine in_engine[] = {
    { 0x23A1A8, "名称的的头", "名称的头" }, { 0x2BA68C, "第江", "帝江" }, { 0x2BB318, "给以做个护腕", "给你做个护腕" },
    { 0x2BB3C8, "给以做个护腕", "给你做个护腕" }, { 0x2BCD54, "好象", "好像" }, { 0x2BD120, "做为", "作为" }, { 0x2BDA68, "寥表", "聊表" },
    { 0x2BDA68, "其它几的地方", "其它几个地方" }, { 0x2BE888, "颖川", "颍川" }, { 0x2BEE60, "好象", "好像" }, { 0x2BF278, "与我回合", "与我会合" },
    { 0x2BF5D8, "混帐", "混账" }, { 0x2C1A18, "好象", "好像" }, { 0x2C1FD8, "过份", "过分" }, { 0x2C31FC, "错帐", "错账" },
    { 0x2C3578, "好象", "好像" }, { 0x2C5328, "象你", "像你" }, { 0x2C5AD4, "象对", "像对" }, { 0x2C5E2C, "长大了嘴巴", "张大了嘴巴" },
    { 0x2C5F9C, "不象", "不像" }, { 0x2C6100, "赖帐", "赖账" }, { 0x2C6230, "陪上", "赔上" }, { 0x2C62E8, "耿着脖子", "梗着脖子" },
    { 0x2C6508, "借掉", "戒掉" }, { 0x2C6660, "转过神来", "转过身来" }, { 0x2C66F4, "很象", "很像" }, { 0x2C7AD4, "一付", "一副" },
    { 0x2C81A8, "小点正好", "小店正好" }, { 0x2C9020, "平空", "凭空" }, { 0x2C9820, "仓惶", "仓皇" }, { 0x2C9878, "象在", "像在" },
    { 0x2C9E00, "刚针", "钢针" }, { 0x2CB1A0, "必需", "必须" }, { 0x2CB398, "做为", "作为" }, { 0x2CB608, "做为", "作为" },
    { 0x2CB9A4, "之仕", "之士" }, { 0x2CBAE8, "颖川", "颍川" }, { 0x2CCB90, "好象", "好像" }, { 0x2CCEE0, "罗嗦", "啰嗦" },
    { 0x2CE0B8, "丁讯", "丁迅" }, { 0x2CE1C0, "丁讯", "丁迅" }, { 0x2CE830, "返悔", "反悔" }, { 0x2CECF8, "好象", "好像" },
    { 0x2CED38, "那个的铁锤", "那个铁锤" }, { 0x2CEE68, "我身的钱", "我身上的钱" }, { 0x2CFBB0, "好象", "好像" }, { 0x2CFDF0, "好象", "好像" },
    { 0x2D0580, "赵来福", "赵来富" }, { 0x2D0640, "那付嘴脸", "那副嘴脸" }, { 0x2D0AC8, "好象", "好像" }, { 0x2D0E20, "好象", "好像" },
    { 0x2D1158, "象是", "像是" }, { 0x2D1478, "脾气象我", "脾气像我" }, { 0x2D15A0, "好象", "好像" }, { 0x2D2018, "不象", "不像" },
    { 0x2D24B8, "好象", "好像" }, { 0x2D260C, "好象", "好像" }, { 0x2D29C8, "好象", "好像" }, { 0x2D2A78, "好象", "好像" },
    { 0x2D336C, "好象", "好像" }, { 0x2D4430, "形式岌岌可危", "形势岌岌可危" }, { 0x2D4860, "就称此良机", "就趁此良机" },
    { 0x2D48F8, "透漏", "透露" }, { 0x2D4CB8, "凡事均事在人为", "凡事皆在人为" }, { 0x2D4CB8, "要得到了本应", "要得到本应" },
    { 0x2D536C, "其它人", "其他人" }, { 0x2D5AE4, "混帐", "混账" }, { 0x2D5B10, "好象", "好像" }, { 0x2D6388, "好象", "好像" },
    { 0x2D6500, "你想不应该", "你想着不应该" }, { 0x2D6920, "好象", "好像" }, { 0x2D6AE8, "好象", "好像" },
    { 0x2D6BA8, "那里有什么神仙", "哪里有什么神仙" }, { 0x2D9138, "认帐", "认账" }, { 0x2D9C20, "‘赢’", "‘嬴’" }, { 0x2DA0B4, "赢政", "嬴政" },
    { 0x2DA570, "不明白着是", "不明摆着是" }, { 0x2DB2F0, "不得以", "不得已" }, { 0x2DB360, "不得以", "不得已" },
    { 0x2DB360, "强行所取", "强行索取" }, { 0x2DB628, "好象", "好像" }, { 0x2DCE50, "齐心协力次才", "齐心协力才" }, { 0x2DD25C, "时侯", "时候" },
    { 0x2DE3B4, "象你", "像你" }, { 0x2DE3B4, "那样成到处闯荡", "那样到处闯荡" }, { 0x2DE430, "象昆", "像昆" },
    { 0x2DEF00, "原来着一切", "原来这一切" }, { 0x2DF7A0, "罗嗦", "啰嗦" }, { 0x2DFEE0, "好象", "好像" }, { 0x2E05E8, "一旨", "一纸" },
    { 0x2E1A60, "象我", "像我" }, { 0x2E35F0, "就些那些", "就凭那些" }, { 0x2E3698, "不及后果", "不计后果" },
    { 0x2E39C8, "在你们看守卫森严", "在你们看来守卫森严" }, { 0x2E3BD8, "朝庭", "朝廷" }, { 0x2E4080, "人材", "人才" }, { 0x2E4748, "好象", "好像" },
    { 0x2E5C88, "打倒咸阳来", "打到咸阳来" }, { 0x2E603C, "罗嗦", "啰嗦" }, { 0x2E6E94, "好象", "好像" }, { 0x2E79A4, "好象", "好像" },
    { 0x2E85A8, "后弈", "后羿" }, { 0x2E87D8, "何俱", "何惧" }, { 0x2E9474, "好象", "好像" }, { 0x2EA1EC, "看了只有", "看来只有" },
    { 0x2EA64C, "好象", "好像" }, { 0x2EC300, "什么以外", "什么意外" }, { 0x2ECC48, "没发打", "没法打" }, { 0x2ECE68, "娶他为妻", "娶她为妻" },
    { 0x2ED830, "言词闪烁", "言辞闪烁" }, { 0x2F0050, "使不通", "行不通" }, { 0x2F01B8, "好象", "好像" }, { 0x2F0CE8, "好象", "好像" },
    { 0x2F13E0, "架式", "架势" }, { 0x2F1428, "撇了一眼", "瞥了一眼" }, { 0x2F1DF4, "到也", "倒也" }, { 0x2F2728, "琢鹿", "涿鹿" },
    { 0x2F27A8, "琢鹿", "涿鹿" }, { 0x2F28A0, "琢鹿", "涿鹿" }, { 0x2F3C60, "好象", "好像" }, { 0x2F4018, "我的利害", "我的厉害" },
    { 0x2F4018, "不计小人过", "不记小人过" }, { 0x2F4568, "好象", "好像" }, { 0x2F4ED0, "进柬", "进谏" }, { 0x2F4ED0, "戏水镇", "戏水村" },
    { 0x2F54F8, "进柬", "进谏" }, { 0x2F64E0, "撇了你一眼", "瞥了你一眼" }, { 0x2F8930, "其它人", "其他人" },
    { 0x2F8944, "在也忍不住", "再也忍不住" }, { 0x2F9F70, "鱼杆", "鱼竿" }, { 0x2F9FF0, "鱼杆", "鱼竿" }, { 0x2FA03C, "鱼杆", "鱼竿" },
    { 0x2FA05C, "鱼杆", "鱼竿" }, { 0x2FA128, "鱼杆", "鱼竿" }, { 0x2FA178, "鱼杆", "鱼竿" }, { 0x2FA1D0, "鱼杆", "鱼竿" },
    { 0x2FA260, "鱼杆", "鱼竿" }, { 0x2FA288, "鱼杆", "鱼竿" }, { 0x2FA2A0, "鱼杆", "鱼竿" }, { 0x2FA308, "鱼杆", "鱼竿" },
    { 0x2FA418, "鱼杆", "鱼竿" }, { 0x2FAEC0, "做为", "作为" }, { 0x2FAF68, "做为", "作为" }, { 0x2FC698, "和氏壁", "和氏璧" },
    { 0x2FD120, "鬂", "鬓" }, { 0x2FD68C, "好象", "好像" }, { 0x2FD848, "好象", "好像" }, { 0x2FD8A8, "好象", "好像" }, { 0x2FDA28, "好象", "好像" },
    { 0x2FDC68, "好象", "好像" }, { 0x2FDCC8, "方园", "方圆" }, { 0x2FDFC4, "好象", "好像" }, { 0x2FE354, "好象", "好像" },
    { 0x2FE5F0, "人材", "人才" }, { 0x2FEC58, "招拱", "招供" }, { 0x2FF108, "好象", "好像" }, { 0x2FFB28, "相反反而有", "反而有" },
    { 0x301540, "让他的儿子", "让她的儿子" }, { 0x301DA0, "好象", "好像" }, { 0x302C88, "好象", "好像" }, { 0x3032AC, "好象", "好像" },
    { 0x304FF8, "小子到有", "小子倒有" }, { 0x304FF8, "到也", "倒也" }, { 0x305410, "做为", "作为" }, { 0x3054E0, "必需", "必须" },
    { 0x306C58, "罗嗦", "啰嗦" }, { 0x306E80, "过份", "过分" }, { 0x308918, "箫何", "萧何" }, { 0x308A10, "箫何", "萧何" },
    { 0x308A98, "箫何", "萧何" }, { 0x308AFC, "箫何", "萧何" }, { 0x308D38, "箫何", "萧何" }, { 0x308F08, "好象", "好像" },
    { 0x30955C, "我这就去找拿", "我这就去拿" }, { 0x30B060, "相识恨晚", "相见恨晚" }, { 0x30C3B4, "好象", "好像" }, { 0x30D108, "好象", "好像" },
    { 0x30D7F8, "鬂", "鬓" }, { 0x30D7F8, "象板", "像板" }, { 0x3107C0, "好象", "好像" }, { 0x310F60, "一但", "一旦" }, { 0x311900, "籍此", "借此" },
    { 0x311DE4, "摧苔", "摧残" }, { 0x312420, "虽时", "随时" }, { 0x3124AC, "联决", "联袂" }, { 0x314010, "颖川", "颍川" },
    { 0x314548, "好象", "好像" }, { 0x314748, "象一", "像一" }, { 0x316378, "墓将", "墓门" }, { 0x316938, "安全皇陵内部", "安全进入皇陵内部" },
    { 0x316E88, "好象", "好像" }, { 0x318038, "象他", "像他" }, { 0x318924, "好象", "好像" }, { 0x318950, "玩艺", "玩意儿" },
    { 0x318E58, "遄起一如刀裁", "翘起如刀裁" }, { 0x319430, "那里会有那种地方", "哪里会有那种地方" }, { 0x31A3C0, "试相", "识相" },
    { 0x31AB1C, "好象", "好像" }, { 0x31AC80, "方园", "方圆" }, { 0x31B450, "就象", "就像" }, { 0x31B514, "好象", "好像" },
    { 0x31BCD0, "这此的", "这次的" }, { 0x31BCD0, "必需", "必须" }, { 0x31CC58, "必需", "必须" }, { 0x31CDA0, "必需", "必须" },
    { 0x31CF70, "必需", "必须" }, { 0x31D100, "必需", "必须" }, { 0x31D808, "籍此", "借此" }, { 0x31DD50, "象是", "像是" },
    { 0x31E6E0, "好象", "好像" }, { 0x31E8A4, "好象", "好像" }, { 0x320C90, "远出", "远处" }, { 0x321BD4, "第江", "帝江" },
    { 0x321C94, "第江", "帝江" }, { 0x321CD0, "第江", "帝江" }, { 0x321E64, "第江", "帝江" }, { 0x322478, "式薇", "式微" },
    { 0x3231A0, "配置断肠散", "配制断肠散" }, { 0x323348, "纵及不上", "纵赶不上" }, { 0x323478, "回复旧日的兴荣", "恢复旧日的繁荣" },
    { 0x3236B0, "好象", "好像" }, { 0x323798, "好象", "好像" }, { 0x3238E0, "好象", "好像" }, { 0x323914, "罗嗦", "啰嗦" },
    { 0x324BC8, "外人战在", "外人站在" }, { 0x3262B0, "暴殓天物", "暴殄天物" }, { 0x326BA8, "真是的", "真实的" }, { 0x327668, "你听过", "你听了" },
    { 0x3289B0, "尽了一批货", "进了一批货" }, { 0x329200, "势比登天", "难比登天" }, { 0x32A310, "好象", "好像" }, { 0x32A3C0, "好象", "好像" },
    { 0x32AFC8, "鱼杆", "鱼竿" }, { 0x32B178, "鱼杆", "鱼竿" }, { 0x32B1E8, "鱼杆", "鱼竿" }, { 0x32B258, "鱼杆", "鱼竿" },
    { 0x32BDB8, "颖阳", "颍阳" }, { 0x32BEC0, "回复常态", "恢复常态" }, { 0x32C900, "满不过", "瞒不过" }, { 0x32D2C0, "赖帐", "赖账" },
    { 0x32DCE8, "眼神很其它", "眼神和其它" }, { 0x32E300, "很多些人", "很多人" }, { 0x32EEE0, "不象", "不像" }, { 0x32FB90, "走头无路", "走投无路" },
    { 0x32FD60, "好象", "好像" }, { 0x330478, "好象", "好像" }, { 0x330528, "不得以", "不得已" }, { 0x330698, "象陈", "像陈" },
    { 0x332290, "好象", "好像" }, { 0x332630, "后弈", "后羿" }, { 0x332828, "夺回了的她", "夺回了她" }, { 0x332D98, "走头无路", "走投无路" },
    { 0x333080, "什么的心事", "什么心事" }, { 0x3336F8, "他老一高兴", "他老人家一高兴" }, { 0x333880, "一旨", "一纸" }, { 0x334720, "逢好", "缝好" },
    { 0x3358A8, "架式", "架势" }, { 0x335B68, "顿包饭", "顿饱饭" }, { 0x335BFC, "不只如何", "不知如何" }, { 0x335FD8, "赢氏", "嬴氏" },
    { 0x33638C, "赢高", "嬴高" }, { 0x336EE4, "罗嗦", "啰嗦" }, { 0x337AA0, "颖川", "颍川" }, { 0x337E48, "颖川", "颍川" },
    { 0x337E94, "颖川", "颍川" }, { 0x338498, "你到不必", "你倒不必" }, { 0x3387F8, "好象", "好像" }, { 0x3388C0, "颖川", "颍川" },
    { 0x338AC4, "这件是确实", "这件事确实" }, { 0x33A288, "颖川", "颍川" }, { 0x33A2C8, "颖川", "颍川" }, { 0x33A93C, "颖川", "颍川" },
    { 0x33AA48, "颖川", "颍川" }, { 0x33AA48, "好象", "好像" }, { 0x33B198, "颖川", "颍川" }, { 0x33B350, "颖川", "颍川" },
    { 0x33B62C, "颖川", "颍川" }, { 0x33C6B0, "变本加利", "变本加厉" }, { 0x33CC10, "构出一个轮廓", "勾出一个轮廓" }, { 0x33D6F0, "好象", "好像" },
    { 0x3A2460, "象鱼", "像鱼" },
};

/* the wrong characters of a text put right, wherever it has them; false: it has them nowhere */
bool put_right(std::string& text, std::string_view wrong, std::string_view right)
{
    const std::string from = gbk_of(wrong), to = gbk_of(right);
    std::size_t at = text.find(from);

    if (at == std::string::npos)
        return false;

    for (; at != std::string::npos; at = text.find(from, at + to.size()))
        text.replace(at, from.size(), to);

    return true;
}

/* ---- the .dlg files ---- */

/*
 * A .dlg file: a head, which tells where the index is and how many numbers
 * it has; the index, for each number the number (-1: it has no text) and the
 * place of its text in the file; the texts, one after the other; how many
 * bytes the texts are.
 *
 * A text: its size, then how many fields it has and the fields, then the
 * size once more. A field is a tag and a number (the tags 100 and 101) or a
 * tag, a string's size and the string with its end. Each of these but the
 * first size is kept under a key of its own: its byte i xor (its size - i -
 * 57h).
 */
constexpr std::string_view magic = "DLGTEXT";
constexpr std::size_t head_size = 0x84, head_index = 0x50, head_numbers = 0x58;
constexpr u32 tag_numbers[] = { 100, 101 };

u32 number_at(std::string_view data, std::size_t at)
{
    u32 number;

    std::memcpy(&number, data.data() + at, sizeof(number));
    return number;
}

void set_number(std::string& data, std::size_t at, u32 number)
{
    std::memcpy(data.data() + at, &number, sizeof(number));
}

/* a run of bytes put under its key, or taken out from under it */
void key(std::span<char> run)
{
    for (std::size_t i = 0; i < run.size(); i++)
        run[i] ^= static_cast<char>(run.size() - i - 0x57);
}

struct Field
{
    u32 tag;
    u32 number;
    std::string string;         /* with its end */

    bool is_number() const { return std::ranges::contains(tag_numbers, tag); }
};

/* the fields of a text (what is between its two sizes); nothing: it is not made as known */
std::optional<std::vector<Field>> fields_of(std::string_view text)
{
    const auto run = [&](std::size_t size) -> std::optional<std::string> {
        if (text.size() < size)
            return std::nullopt;

        std::string bytes(text.substr(0, size));

        text.remove_prefix(size);
        key(bytes);
        return bytes;
    };

    const auto number = [&] { return run(sizeof(u32)).transform([](const std::string& bytes) { return number_at(bytes, 0); }); };

    const auto count = number();
    std::vector<Field> fields;

    for (u32 i = 0; count && i < *count; i++)
    {
        const auto tag = number();
        Field field = { .tag = tag.value_or(0) };

        if (!tag)
            return std::nullopt;

        if (field.is_number())
        {
            const auto value = number();

            if (!value)
                return std::nullopt;

            field.number = *value;
        }
        else
        {
            auto string = number().and_then(run);

            if (!string)
                return std::nullopt;

            field.string = std::move(*string);
        }

        fields.push_back(std::move(field));
    }

    return count && text.empty() ? std::optional(std::move(fields)) : std::nullopt;
}

/* a text of these fields, with both its sizes */
std::string text_of(std::span<const Field> fields)
{
    std::string text(sizeof(u32), '\0');

    const auto run = [&](std::string_view bytes) {
        const std::size_t at = text.size();

        text += bytes;
        key(std::span(text).subspan(at));
    };

    const auto number = [&](u32 value) { run({ reinterpret_cast<const char*>(&value), sizeof(value) }); };

    number(static_cast<u32>(fields.size()));

    for (const Field& field : fields)
    {
        number(field.tag);

        if (field.is_number())
            number(field.number);
        else
        {
            number(static_cast<u32>(field.string.size()));
            run(field.string);
        }
    }

    const u32 size = static_cast<u32>(text.size());

    set_number(text, 0, size);
    number(size);
    return text;
}

/* a text of a file: its number, and where it is (with both its sizes) */
struct Place
{
    u32 number;
    std::size_t at, size;
};

/*
 * A file's texts in their order in the file; nothing: it is not laid out as
 * the .dlg files known, the texts each after the one before from the index's
 * end to the file's last four bytes.
 */
std::optional<std::vector<Place>> places_of(std::string_view file)
{
    if (file.size() < head_size + sizeof(u32) || !file.starts_with(magic))
        return std::nullopt;

    const std::size_t index = number_at(file, head_index), numbers = number_at(file, head_numbers);
    const std::size_t end = file.size() - sizeof(u32);

    if (index > end || numbers > (end - index) / 8)
        return std::nullopt;

    std::vector<Place> places;

    for (std::size_t n = 0; n < numbers; n++)
        if (static_cast<int>(number_at(file, index + 8 * n)) >= 0)
            places.push_back({ static_cast<u32>(n), number_at(file, index + 8 * n + 4), 0 });

    std::ranges::sort(places, {}, &Place::at);

    std::size_t at = index + 8 * numbers;

    for (Place& place : places)
    {
        if (place.at != at || end - at < 2 * sizeof(u32))
            return std::nullopt;

        place.size = number_at(file, at) + sizeof(u32);

        if (place.size < 3 * sizeof(u32) || place.size > end - at)
            return std::nullopt;

        at += place.size;
    }

    return at == end && number_at(file, end) == end - (index + 8 * numbers) ? std::optional(std::move(places)) : std::nullopt;
}

bool same_file(std::string_view a, std::string_view b)
{
    return a.size() == b.size() && _strnicmp(a.data(), b.data(), a.size()) == 0;
}

auto corrections_of(std::string_view name)
{
    return in_files | std::views::filter([=](const InFile& c) { return same_file(c.file, name); });
}

/* a text with these corrections made; nothing: it is not made as known, or has not the characters of one */
std::optional<std::string> corrected(std::string_view text, std::ranges::input_range auto&& corrections)
{
    auto fields = fields_of(text.substr(sizeof(u32), text.size() - 2 * sizeof(u32)));

    if (!fields)
        return std::nullopt;

    for (const InFile& c : corrections)
        if (std::ranges::count_if(*fields, [&](Field& field) { return put_right(field.string, c.wrong, c.right); }) == 0)
            return std::nullopt;

    return text_of(*fields);
}

}

bool mends(std::string_view name)
{
    return !std::ranges::empty(corrections_of(name));
}

std::optional<std::string> mend(std::string_view name, std::string_view file)
{
    const auto places = places_of(file);

    if (!places || places->empty())
    {
        log_line("texts: {} is not as expected, left as it is", name);
        return std::nullopt;
    }

    const std::size_t index = number_at(file, head_index), first = places->front().at;
    std::string mended(file.substr(0, first));
    int texts = 0;

    for (const Place& place : *places)
    {
        const std::string_view text = file.substr(place.at, place.size);
        auto ours = corrections_of(name) | std::views::filter([&](const InFile& c) { return static_cast<u32>(c.number) == place.number; });

        set_number(mended, index + 8 * place.number + 4, static_cast<u32>(mended.size()));

        if (std::ranges::empty(ours))
        {
            mended += text;
            continue;
        }

        if (auto made = corrected(text, ours))
        {
            mended += *made;
            texts++;
        }
        else
        {
            log_line("texts: {}'s text {} is not as expected, left as it is", name, place.number);
            mended += text;
        }
    }

    const u32 size = static_cast<u32>(mended.size() - first);

    mended.append(reinterpret_cast<const char*>(&size), sizeof(size));
    log_line("texts: {} corrected ({} texts)", name, texts);
    return texts ? std::optional(std::move(mended)) : std::nullopt;
}

/* ---- EasyRPG.dll's strings ---- */

namespace
{

constexpr std::size_t longest = 4096;   /* no string of the engine's is as long */

/*
 * Whatever of EasyRPG.dll's code and data holds the address of one of its
 * strings (the DLL's own list of the addresses in it, by which Windows moves
 * it), given another string's: what the scripts say is pushed by address.
 */
int point_to(BYTE* engine, DWORD address, const char* string)
{
    const auto& head = at<IMAGE_NT_HEADERS32>(engine, at<IMAGE_DOS_HEADER>(engine).e_lfanew);
    const IMAGE_DATA_DIRECTORY& all = head.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
    int pointed = 0;

    for (DWORD done = 0; done + sizeof(IMAGE_BASE_RELOCATION) <= all.Size;)
    {
        const auto& block = at<IMAGE_BASE_RELOCATION>(engine, all.VirtualAddress + done);

        if (block.SizeOfBlock < sizeof(block) || block.SizeOfBlock > all.Size - done)
            break;

        const std::span entries(reinterpret_cast<const WORD*>(&block + 1), (block.SizeOfBlock - sizeof(block)) / sizeof(WORD));

        for (WORD entry : entries)
        {
            BYTE*& held = at<BYTE*>(engine, block.VirtualAddress + (entry & 0xFFF));

            if (entry >> 12 == IMAGE_REL_BASED_HIGHLOW && held == engine + address)
                pointed += patch::write_value(&held, string);
        }

        done += block.SizeOfBlock;
    }

    return pointed;
}

/* a string of the engine's with its corrections: in its place where it is no longer, else one of ours and all that held its address pointed to that */
bool correct(BYTE* engine, std::ranges::forward_range auto&& corrections)
{
    static std::deque<std::string> ours;    /* strings longer than the engine's, kept for it */

    const DWORD address = std::ranges::begin(corrections)->address;
    char* string = &at<char>(engine, address);
    const std::size_t size = strnlen(string, longest);
    std::string text(string, size);

    if (size == longest)
        return false;

    for (const InEngine& c : corrections)
        if (!put_right(text, c.wrong, c.right))
            return false;

    if (text.size() <= size)
        return patch::write(string, { reinterpret_cast<const BYTE*>(text.c_str()), text.size() + 1 });

    return point_to(engine, address, ours.emplace_back(std::move(text)).c_str()) > 0;
}

}

void init()
{
    BYTE* engine = engine::base();

    if (!engine)
        return;

    int strings = 0;

    for (auto&& of_one : in_engine | std::views::chunk_by([](const InEngine& a, const InEngine& b) { return a.address == b.address; }))
    {
        if (correct(engine, of_one))
            strings++;
        else
            log_line("texts: the engine's string at {:X} is not as expected, left as it is", of_one.front().address);
    }

    log_line("texts: {} of the engine's strings corrected", strings);
}

}
