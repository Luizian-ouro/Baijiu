/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Games that need special treatment, made by scripts/steam-games.py from the
 * program "proton" of Proton, whose copyright and licence are:
 *
 * Copyright (c) 2018-2022, Valve Corporation
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without modification,
 * are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice, this
 * list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 * this list of conditions and the following disclaimer in the documentation and/or
 * other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its contributors
 * may be used to endorse or promote products derived from this software without
 * specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR
 * ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
 * (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON
 * ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 * SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */
static const struct steam_games {
	const char *option;
	const char *variable, *value;
	const char *override;
	const char *games;
} steam_games[] = {
	{ .variable = "WINE_CPU_TOPOLOGY", .value = "16", .games =
		"19900 20920 35130 55150 65540 204450 298110 316260" },
	{ .variable = "WINE_CPU_TOPOLOGY", .value = "8", .games =
		"10150 15620 20570 56400 115320 259170" },
	{ .variable = "WINE_CPU_TOPOLOGY", .value = "4", .games =
		"11440 618970" },
	{ .variable = "WINE_CPU_TOPOLOGY", .value = "1", .games =
		"2229830" },
	{ .variable = "WINE_CPU_TOPOLOGY", .value = "30", .games =
		"286810" },
	{ .variable = "WINE_CPU_TOPOLOGY", .value = "28", .games =
		"70000" },
	{ .variable = "WINE_CPU_TOPOLOGY", .value = "P", .games =
		"1038250" },
	{ .option = "nomfdxgiman", .games =
		"1331440 2620730 2712910 2882920" },
	{ .option = "noopwr", .games =
		"230410 495420 813780 933110 962130 976730 1017900 1056090 1097840 1172620 "
		"1180660 1184050 1189800 1238430 1240440 1244950 1250410 1266670 1293830 1466860 "
		"1551360 1672970 3513350 3728370" },
	{ .option = "noforcelgadd", .games =
		"2710 888040 1621680" },
	{ .option = "hidevggpu", .games =
		"257420 2021880" },
	{ .option = "hideintelgpu", .games =
		"1977170" },
	{ .option = "heapdelayfree", .games =
		"202990 212910 499100 789910 876340 1183470 1404090 2052410" },
	{ .option = "heapzeromemory", .games =
		"21980 553850 2055290" },
	{ .option = "heaptopdown", .games =
		"71230 3328910" },
	{ .option = "nofsync", .games =
		"2630 201510 414740 1060210 1233880" },
	{ .option = "noesync", .games =
		"2630 201510 414740 1060210 1233880" },
	{ .option = "disablenvapi", .games =
		"435150 1088850 1418100 1761380 1939100 2080180 2176900 2853730" },
	{ .option = "hidenvgpu", .games =
		"2698940" },
	{ .option = "forcenvapi", .games =
		"1577120 2395210" },
	{ .option = "hideapu", .games =
		"1252330" },
	{ .option = "fnad3d11", .games =
		"249610 280200 287240 312530 448230 512490 1072860" },
	{ .option = "noxalia", .games =
		"247660 1026680 3513350 3837340" },
	{ .option = "nohardwarescheduling", .games =
		"275850 2012840" },
	{ .variable = "WINE_HIDE_AMD_GPU", .value = "1", .games =
		"1282690" },
	{ .variable = "WINE_HIDE_AMD_CPU", .value = "1", .games =
		"17300 17340" },
	{ .variable = "WINE_DISABLE_GAMESCOPE_MAX_SIZE_HACK", .value = "1", .games =
		"3495730 3754990" },
	{ .variable = "OPENSSL_ia32cap", .value = "~0x20000000", .games =
		"285190 366870 386360 392110 399810 406970 415200 420290 425670 433100 433530 "
		"437630 442780 447020 451520 463150 469610 485030 487720 492230 521890 522020 "
		"535850 544920 551770 556180 558260 561600 649950 661920 682990 711750 748360 "
		"759740 775900 783170 798290 824280 834280 879420 882020 890880 967390 968870 "
		"996580 1029890 1051200 1052070 1055610 1058450 1092660 1096570 1133320 1150080 "
		"1195460 1237970 1342260" },
	{ .override = "ddraw=n,b", .games =
		"500810 4249100 4249110 4249130 4249150" },
	{ .override = "dinput=n,b", .games =
		"3780660" },
	{ .override = "winmm=n,b", .games =
		"2471120" },
	{ .override = "gameinput=d", .games =
		"1928420" },
	{ .variable = "WINE_MONO_HIDETYPES", .value = "1", .games =
		"1183470" },
	{ .variable = "PROTON_USE_WOW64", .value = "1", .games =
		"747920 4005300" },
	{ .variable = "PROTON_LIMIT_RESOLUTIONS", .value = "16", .games =
		"39540" },
	{ .variable = "PROTON_SPOOF_STEAMINPUT_VIDPID", .value = "1", .games =
		"250900 297860 939960" },
	{ .override = "atiadlxx=b", .games =
		"2767030" },
	{ .variable = "PROTON_LIMIT_ADDRESS_SPACE", .value = "1", .games =
		"1282270 2963870 4212480" },
	{ .variable = "PROTON_LIMIT_RESOLUTIONS", .value = "32", .games =
		"229480 357190 374320 524220 730830 814380" },
};
