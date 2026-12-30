/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Which files of a Windows are of use here, for "lsw windows-setup"
 *
 * What a DLL needs from others is checked with the files themselves.  This table
 * says what no such check can find: which files must stay ours, which are better
 * than ours or missing here, and which only help some programs.  It follows from
 *
 *  - what Winetricks installs in place of the parts of Wine, which is known to
 *    run on Wine, though mostly from older versions of Windows,
 *  - how much of a DLL is a stub in Wine's .spec files, given as "35 of 35",
 *  - whether ours has a part that runs on Linux.  Such DLLs are never replaced;
 *    windows-setup looks for these itself.
 *
 * The first entry that fits a file counts.
 */
#ifndef LSW_WINFILES_H
#define LSW_WINFILES_H

enum use { DEFAULT, REQUEST, NEVER };

static const struct windows_files {
	enum use use;
	const char *group;
	/* .dll may be left out; those joined by + are only of use together */
	const char *files;
	const char *reason;
	const char *dir;	/* in the directory of Windows; NULL: System32 and SysWOW64 */
} windows_files[] = {
	/* ---- set up unless something else is asked for ---- */
	{ .use = DEFAULT, .group = "fonts", .dir = "Fonts",
	  .files = "*.ttf *.ttc *.otf",
	  .reason = "the fonts that programs expect; here are only some with the same widths" },
	{ .use = DEFAULT, .group = "colors", .dir = "System32/spool/drivers/color",
	  .files = "*.icc *.icm",
	  .reason = "color profiles, which are only data; here is only the one for sRGB" },
	{ .use = DEFAULT, .group = "midi", .dir = "System32/drivers",
	  .files = "gm.dls",
	  .reason = "the instruments of DirectMusic, which are missing here" },
	{ .use = DEFAULT, .group = "mfc",
	  .files = "mfc42 mfc42u mfc40 mfc40u",
	  .reason = "the first MFC, which is missing here and which many old programs need" },
	{ .use = DEFAULT, .group = "visualbasic",
	  .files = "msvbvm60",
	  .reason = "runs the programs of Visual Basic 6 and is missing here" },
	{ .use = DEFAULT, .group = "shaders",
	  .files = "d3dcompiler_47",
	  .reason = "translates shaders, for which ours lacks 10 of 29 functions; it only calculates, Direct3D itself stays ours" },
	{ .use = DEFAULT, .group = "xml",
	  .files = "msxml3+msxml3r msxml6+msxml6r",
	  .reason = "for programs that need more of XSLT and schemas than ours has" },
	{ .use = DEFAULT, .group = "database",
	  .files = "esent",
	  .reason = "the database engine of Windows, a stub here (336 of 336 functions)" },
	{ .use = DEFAULT, .group = "ribbon",
	  .files = "uiribbon+uiribbonres",
	  .reason = "the ribbon of WordPad and others, of which ours only has the outside" },
	{ .use = DEFAULT, .group = "delta",
	  .files = "msdelta",
	  .reason = "applies the patches of installers, a stub here (15 of 15 functions)" },

	/* ---- only if asked for: each replaces something that works for most programs ---- */
	{ .use = REQUEST, .group = "richedit",
	  .files = "msftedit+msls31 riched20+msls31",
	  .reason = "text fields with formats, tables and objects" },
	{ .use = REQUEST, .group = "directmusic",
	  .files = "dmusic+dmsynth dmband dmcompos dmime dmloader dmscript dmstyle dswave",
	  .reason = "music of old games" },
	{ .use = REQUEST, .group = "directshow",
	  .files = "quartz qasf+wmvcore+wmasf qdvd qedit devenum amstream",
	  .reason = "videos of old programs; needs codecs, while ours uses those of Linux" },
	{ .use = REQUEST, .group = "directplay",
	  .files = "dplayx+dpwsockx+dpmodemx dpnet+dpnathlp dpnhpast dpnhupnp dpnlobby",
	  .reason = "networks of old games; Windows has them as an optional feature, so they may not be on the medium" },
	{ .use = REQUEST, .group = "mediafoundation",
	  .files = "mfplat+rtworkq+mf+mfcore mfreadwrite mfplay msmpeg2vdec msmpeg2adec mfmp4srcsnk "
		"mfasfsrcsnk mfmpeg2srcsnk mfh264enc evr wmvdecod wmadmod colorcnv resampledmo",
	  .reason = "videos of newer programs; ours uses the codecs of Linux; editions called N don't have them" },
	{ .use = REQUEST, .group = "scripts",
	  .files = "jscript vbscript scrrun msscript.ocx wshom.ocx scrobj",
	  .reason = "JScript, VBScript and their objects" },
	{ .use = REQUEST, .group = "gdiplus",
	  .files = "gdiplus",
	  .reason = "for programs that depend on how exactly texts and curves are drawn" },
	{ .use = REQUEST, .group = "imaging",
	  .files = "windowscodecs+windowscodecsext wmphoto",
	  .reason = "pictures; for formats that ours doesn't have" },
	{ .use = REQUEST, .group = "help",
	  .files = "itircl itss hhctrl.ocx",
	  .reason = "help files (.chm) with search and index" },
	{ .use = REQUEST, .group = "jet",
	  .files = "msjet40+msjtes40+msjint40+mswstr10+mswdat10+expsrv+vbajet32 msjetoledb40 msjter40 msrd2x40 "
		"msrd3x40 msrepl40 msexcl40 msexch40 msltus40 mspbde40 mstext40 msxbde40",
	  .reason = "databases of Access, for 32-bit programs" },
	{ .use = REQUEST, .group = "internet",
	  .files = "wininet+urlmon+iertutil winhttp+webio",
	  .reason = "for programs that depend on details of Internet Explorer's connections; TLS stays ours" },
	{ .use = REQUEST, .group = "xmllite",
	  .files = "xmllite",
	  .reason = "a small reader of XML" },
	{ .use = REQUEST, .group = "accessibility",
	  .files = "oleacc+oleaccrc",
	  .reason = "what screen readers and tests ask windows" },
	{ .use = REQUEST, .group = "counters",
	  .files = "pdh",
	  .reason = "performance counters, half of them stubs here (99 of 163 functions)" },
	{ .use = REQUEST, .group = "printing",
	  .files = "prntvpt",
	  .reason = "settings of printers as XML" },
	{ .use = REQUEST, .group = "dxdiagn",
	  .files = "dxdiagn",
	  .reason = "describes the hardware to games" },
	{ .use = REQUEST, .group = "cabinet",
	  .files = "cabinet",
	  .reason = "archives (.cab)" },
	{ .use = REQUEST, .group = "debugging",
	  .files = "dbghelp dbgcore",
	  .reason = "symbols and dumps of crashes (60 of 223 functions are stubs here)" },
	{ .use = REQUEST, .group = "xaudio",
	  .files = "xaudio2_8 xaudio2_9 x3daudio1_7 xapofx1_5",
	  .reason = "sound of games, though ours is known to work well" },
	{ .use = REQUEST, .group = "fontembedding",
	  .files = "t2embed fontsub",
	  .reason = "fonts in documents (14 of 25 functions are stubs here)" },

	/* ---- not even if asked for ---- */
	{ .use = NEVER,
	  .files = "api-* ext-*",
	  .reason = "is only a name for other DLLs" },
	{ .use = NEVER,
	  .files = "*.sys *.exe *.com *.drv *.cpl *.scr *.efi *.msc *.nls",
	  .reason = "belongs to a kernel, a driver or the desktop of Windows" },
	{ .use = NEVER,
	  .files = "ntdll kernel32 kernelbase win32u user32 gdi32 gdi32full gdiplus_* advapi32 sechost rpcrt4 psapi "
		"msvcrt ucrtbase* msvcp_win wow64* imm32 lpk usp10 version userenv profapi powrprof umpdc apphelp verifier "
		"wtsapi32 winsta winlogon* lsa* sam* basesrv csr* winsrv* ntmarta fltlib wevtapi",
	  .reason = "talks to the kernel or to services through interfaces that change with each version of Windows" },
	{ .use = NEVER,
	  .files = "combase ole32 oleaut32 olepro32 coml2 clbcatq rpcss actxprxy propsys",
	  .reason = "is a part of COM, whose parts only fit to each other" },
	{ .use = NEVER,
	  .files = "ws2_32 wsock32 mswsock iphlpapi dnsapi nsi winnsi dhcpcsvc* fwpuclnt netapi32 netutils srvcli "
		"wkscli wlanapi rasapi32 httpapi",
	  .reason = "talks to the network drivers of Windows" },
	{ .use = NEVER,
	  .files = "d3d* dxgi* dxcore* dx?32 ddraw* d2d1* dwrite* dcomp* dwm* opengl32 glu32 vulkan* uxtheme dxva2 mscms",
	  .reason = "talks to the graphics drivers of Windows; here DXVK, vkd3d-proton and Wine do that" },
	{ .use = NEVER,
	  .files = "winmm* mmdevapi audioses audioeng dsound ksuser wdmaud* avrt msacm32 midimap",
	  .reason = "talks to the audio service of Windows" },
	{ .use = NEVER,
	  .files = "crypt32 crypt* bcrypt* ncrypt* rsaenh dssenh schannel secur32 sspicli wintrust kerberos msv1_0 "
		"credui webauthn tbs dpapi*",
	  .reason = "keeps keys and certificates in services of Windows" },
	{ .use = NEVER,
	  .files = "setupapi cfgmgr32 devobj newdev drvstore hid winusb winspool spoolss localspl dinput* xinput* "
		"gameinput* sensorsapi winscard wiaservc sti",
	  .reason = "talks to drivers" },
	{ .use = NEVER,
	  .files = "shell32 shlwapi shcore comctl32 comdlg32 explorerframe windows.* twinapi* wintypes coremessaging* "
		"coreuicomponents textinputframework inputhost msctf* uiautomationcore dui70 duser",
	  .reason = "is a part of the desktop of Windows" },
	{ .use = NEVER,
	  .files = "mshtml ieframe jscript9* edgehtml chakra* mscoree* clr* mscor*",
	  .reason = "needs the installation of Internet Explorer or .NET" },
	{ .use = NEVER,
	  .files = "kbd*",
	  .reason = "is a keyboard layout; those of the Linux desktop are used" },
	{ .use = NEVER,
	  .files = "msi msihnd sapi sxs wer taskschd qmgr* wuapi* updspapi wmi* wbem* fastprox",
	  .reason = "belongs to a service that is ours" },
};

#endif
