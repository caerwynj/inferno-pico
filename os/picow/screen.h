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
extern void	cursormode(int);

/* devdraw.c */
extern int	drawactiveclients(void);

/* kbd_pico.c & usb_mouse_pico.c */
extern void	picocalc_kbd_poll(void);
extern void	usb_mouse_poll(void);

/* lcd_pico.c */
extern int	lcd_pico_init(void);
extern void	lcd_pico_blank(int);
extern void	lcd_pico_flush_rgb565(int, int, int, int, ulong, int, int);
extern void	lcd_pico_set_cursor_shape(int, int, const uchar*, const uchar*);
extern void	lcd_pico_set_cursor_pos(int, int, int, int);

#define ishwimage(i)	1		/* for ../port/devdraw.c */
