#ifndef _DEV_UART_H_
#define _DEV_UART_H_
int	uart_rxchar(int);		/* tty layer input; -1 = queue full */
extern void (*uart_rxwake)(void);	/* console input queue has room again */
int	pl011_cnattach(int);
void	pl011_intr_attach(int);
int	qcgeni_cnattach(int);
void	qcgeni_intr_attach(int);
void	console_init(void);		/* pick from /chosen/stdout-path */
void	console_intr_init(void);
#endif
