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
extern Memimage *gscreen;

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
extern void	cursormove(int, int);

/* devdraw.c */
extern int	drawactiveclients(void);

/* ili9225_pico.c */
extern int	ili9225_init(void);
extern void	ili9225_blank(int);
extern void	ili9225_flush_cmap8(int, int, int, int, const uchar*, int, const ushort*);
extern void	ili9225_set_cursor_shape(int, int, const uchar*, const uchar*);
extern void	ili9225_set_cursor_pos(int, int, int);

#define ishwimage(i)	1		/* for ../port/devdraw.c */
