extern unsigned char root11code[] __attribute__ ((section(".flashdata")))  ;
extern int root11len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root12code[] __attribute__ ((section(".flashdata")))  ;
extern int root12len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root13code[] __attribute__ ((section(".flashdata")))  ;
extern int root13len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root14code[] __attribute__ ((section(".flashdata")))  ;
extern int root14len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root15code[] __attribute__ ((section(".flashdata")))  ;
extern int root15len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root16code[] __attribute__ ((section(".flashdata")))  ;
extern int root16len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root17code[] __attribute__ ((section(".flashdata")))  ;
extern int root17len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root18code[] __attribute__ ((section(".flashdata")))  ;
extern int root18len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root19code[] __attribute__ ((section(".flashdata")))  ;
extern int root19len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root20code[] __attribute__ ((section(".flashdata")))  ;
extern int root20len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root21code[] __attribute__ ((section(".flashdata")))  ;
extern int root21len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root22code[] __attribute__ ((section(".flashdata")))  ;
extern int root22len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root23code[] __attribute__ ((section(".flashdata")))  ;
extern int root23len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root24code[] __attribute__ ((section(".flashdata")))  ;
extern int root24len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root25code[] __attribute__ ((section(".flashdata")))  ;
extern int root25len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root26code[] __attribute__ ((section(".flashdata")))  ;
extern int root26len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root27code[] __attribute__ ((section(".flashdata")))  ;
extern int root27len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root28code[] __attribute__ ((section(".flashdata")))  ;
extern int root28len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root29code[] __attribute__ ((section(".flashdata")))  ;
extern int root29len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root30code[] __attribute__ ((section(".flashdata")))  ;
extern int root30len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root31code[] __attribute__ ((section(".flashdata")))  ;
extern int root31len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root32code[] __attribute__ ((section(".flashdata")))  ;
extern int root32len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root33code[] __attribute__ ((section(".flashdata")))  ;
extern int root33len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root34code[] __attribute__ ((section(".flashdata")))  ;
extern int root34len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root35code[] __attribute__ ((section(".flashdata")))  ;
extern int root35len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root36code[] __attribute__ ((section(".flashdata")))  ;
extern int root36len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root37code[] __attribute__ ((section(".flashdata")))  ;
extern int root37len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root38code[] __attribute__ ((section(".flashdata")))  ;
extern int root38len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root39code[] __attribute__ ((section(".flashdata")))  ;
extern int root39len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root40code[] __attribute__ ((section(".flashdata")))  ;
extern int root40len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root41code[] __attribute__ ((section(".flashdata")))  ;
extern int root41len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root42code[] __attribute__ ((section(".flashdata")))  ;
extern int root42len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root43code[] __attribute__ ((section(".flashdata")))  ;
extern int root43len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root44code[] __attribute__ ((section(".flashdata")))  ;
extern int root44len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root45code[] __attribute__ ((section(".flashdata")))  ;
extern int root45len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root46code[] __attribute__ ((section(".flashdata")))  ;
extern int root46len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root47code[] __attribute__ ((section(".flashdata")))  ;
extern int root47len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root48code[] __attribute__ ((section(".flashdata")))  ;
extern int root48len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root49code[] __attribute__ ((section(".flashdata")))  ;
extern int root49len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root50code[] __attribute__ ((section(".flashdata")))  ;
extern int root50len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root51code[] __attribute__ ((section(".flashdata")))  ;
extern int root51len __attribute__ ((section(".flashdata"))) ;
extern unsigned char root52code[] __attribute__ ((section(".flashdata")))  ;
extern int root52len __attribute__ ((section(".flashdata"))) ;
int rootmaxq = 53;
Dirtab roottab[53] __attribute__ ((section(".flashdata"))) = {
	"",	{0, 0, QTDIR},	 0,	0555,
	"chan",	{1, 0, QTDIR},	 0,	0555,
	"dev",	{2, 0, QTDIR},	 0,	0555,
	"dis",	{3, 0, QTDIR},	 0,	0555,
	"env",	{4, 0, QTDIR},	 0,	0555,
	"fd",	{5, 0, QTDIR},	 0,	0555,
	"net",	{6, 0, QTDIR},	 0,	0555,
	"prog",	{7, 0, QTDIR},	 0,	0555,
	"osinit.dis",	{8, 0, QTFILE},	 0,	0444,
	"math",	{9, 0, QTDIR},	 0,	0555,
	"tiny",	{10, 0, QTDIR},	 0,	0555,
	"lib",	{11, 0, QTDIR},	 0,	0555,
	"ls.dis",	{12, 0, QTFILE},	 0,	0444,
	"ps.dis",	{13, 0, QTFILE},	 0,	0444,
	"ns.dis",	{14, 0, QTFILE},	 0,	0444,
	"cat.dis",	{15, 0, QTFILE},	 0,	0444,
	"pwd.dis",	{16, 0, QTFILE},	 0,	0444,
	"echo.dis",	{17, 0, QTFILE},	 0,	0444,
	"cd.dis",	{18, 0, QTFILE},	 0,	0444,
	"bind.dis",	{19, 0, QTFILE},	 0,	0444,
	"mount.dis",	{20, 0, QTFILE},	 0,	0444,
	"sleep.dis",	{21, 0, QTFILE},	 0,	0444,
	"grep.dis",	{22, 0, QTFILE},	 0,	0444,
	"fc.dis",	{23, 0, QTFILE},	 0,	0444,
	"read.dis",	{24, 0, QTFILE},	 0,	0444,
	"stack.dis",	{25, 0, QTFILE},	 0,	0444,
	"sum.dis",	{26, 0, QTFILE},	 0,	0444,
	"tail.dis",	{27, 0, QTFILE},	 0,	0444,
	"xd.dis",	{28, 0, QTFILE},	 0,	0444,
	"zeros.dis",	{29, 0, QTFILE},	 0,	0444,
	"wc.dis",	{30, 0, QTFILE},	 0,	0444,
	"test.dis",	{31, 0, QTFILE},	 0,	0444,
	"tee.dis",	{32, 0, QTFILE},	 0,	0444,
	"time.dis",	{33, 0, QTFILE},	 0,	0444,
	"tr.dis",	{34, 0, QTFILE},	 0,	0444,
	"env.dis",	{35, 0, QTFILE},	 0,	0444,
	"fibonacci.dis",	{36, 0, QTFILE},	 0,	0444,
	"crackerbarrel.dis",	{37, 0, QTFILE},	 0,	0444,
	"genprimes.dis",	{38, 0, QTFILE},	 0,	0444,
	"primes.dis",	{39, 0, QTFILE},	 0,	0444,
	"sh.dis",	{40, 0, QTFILE},	 0,	0444,
	"broke.dis",	{41, 0, QTFILE},	 0,	0444,
	"rm.dis",	{42, 0, QTFILE},	 0,	0444,
	"readdir.dis",	{43, 0, QTFILE},	 0,	0444,
	"workdir.dis",	{44, 0, QTFILE},	 0,	0444,
	"daytime.dis",	{45, 0, QTFILE},	 0,	0444,
	"bufio.dis",	{46, 0, QTFILE},	 0,	0444,
	"string.dis",	{47, 0, QTFILE},	 0,	0444,
	"arg.dis",	{48, 0, QTFILE},	 0,	0444,
	"env.dis",	{49, 0, QTFILE},	 0,	0444,
	"regex.dis",	{50, 0, QTFILE},	 0,	0444,
	"debug.dis",	{51, 0, QTFILE},	 0,	0444,
	"crc.dis",	{52, 0, QTFILE},	 0,	0444,
};
Rootdata rootdata[53] __attribute__ ((section(".flashdata"))) = {
	0,	 &roottab[1],	 8,	nil,
	0,	 nil,	 0,	 nil,
	0,	 nil,	 0,	 nil,
	0,	 &roottab[9],	 27,	nil,
	0,	 nil,	 0,	 nil,
	0,	 nil,	 0,	 nil,
	0,	 nil,	 0,	 nil,
	0,	 nil,	 0,	 nil,
	0,	 root11code,	 0,	 &root11len,
	3,	 &roottab[36],	 4,	nil,
	3,	 &roottab[40],	 3,	nil,
	3,	 &roottab[43],	 10,	nil,
	3,	 root15code,	 0,	 &root15len,
	3,	 root16code,	 0,	 &root16len,
	3,	 root17code,	 0,	 &root17len,
	3,	 root18code,	 0,	 &root18len,
	3,	 root19code,	 0,	 &root19len,
	3,	 root20code,	 0,	 &root20len,
	3,	 root21code,	 0,	 &root21len,
	3,	 root22code,	 0,	 &root22len,
	3,	 root23code,	 0,	 &root23len,
	3,	 root24code,	 0,	 &root24len,
	3,	 root25code,	 0,	 &root25len,
	3,	 root30code,	 0,	 &root30len,
	3,	 root31code,	 0,	 &root31len,
	3,	 root32code,	 0,	 &root32len,
	3,	 root33code,	 0,	 &root33len,
	3,	 root34code,	 0,	 &root34len,
	3,	 root35code,	 0,	 &root35len,
	3,	 root36code,	 0,	 &root36len,
	3,	 root37code,	 0,	 &root37len,
	3,	 root38code,	 0,	 &root38len,
	3,	 root39code,	 0,	 &root39len,
	3,	 root40code,	 0,	 &root40len,
	3,	 root41code,	 0,	 &root41len,
	3,	 root42code,	 0,	 &root42len,
	9,	 root26code,	 0,	 &root26len,
	9,	 root27code,	 0,	 &root27len,
	9,	 root28code,	 0,	 &root28len,
	9,	 root29code,	 0,	 &root29len,
	10,	 root12code,	 0,	 &root12len,
	10,	 root13code,	 0,	 &root13len,
	10,	 root14code,	 0,	 &root14len,
	11,	 root43code,	 0,	 &root43len,
	11,	 root44code,	 0,	 &root44len,
	11,	 root45code,	 0,	 &root45len,
	11,	 root46code,	 0,	 &root46len,
	11,	 root47code,	 0,	 &root47len,
	11,	 root48code,	 0,	 &root48len,
	11,	 root49code,	 0,	 &root49len,
	11,	 root50code,	 0,	 &root50len,
	11,	 root51code,	 0,	 &root51len,
	11,	 root52code,	 0,	 &root52len,
};
