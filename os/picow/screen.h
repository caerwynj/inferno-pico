typedef struct Cursor Cursor;
typedef struct Cursorinfo Cursorinfo;

#define CURSWID 16
#define CURSHGT 16

struct Cursor {
	Point	offset;
	uchar	clr[CURSWID/BI2BY*CURSHGT];
	uchar	set[CURSWID/BI2BY*CURSHGT];
};

struct Cursorinfo {
	Cursor;
	Lock;
};

extern Cursorinfo cursor;
extern Cursor arrow;

/* screen.c */
extern void	screeninit(void);
extern void	screenconsinit(void);
extern void	blankscreen(int);
extern void	flushmemscreen(Rectangle);
extern uchar*	attachscreen(Rectangle*, ulong*, int*, int*, int*);
extern void	getcolor(ulong, ulong*, ulong*, ulong*);
extern int	setcolor(ulong, ulong, ulong, ulong);
extern int	cursoron(int);
extern void	cursoroff(int);
extern void	setcursor(Cursor*);

/* devdraw.c */
extern int	drawactiveclients(void);

/* lcd_pico.c */
extern int	lcd_pico_init(void);
extern void	lcd_pico_blank(int);
extern void	lcd_pico_flush_rgb565(int, int, int, int, ulong, int, int);

#define ishwimage(i)	1		/* for ../port/devdraw.c */
