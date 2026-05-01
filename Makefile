CC      = cc
CFLAGS  = -Wall -Wextra -pedantic

mycp: mycp.c
	$(CC) $(CFLAGS) -o mycp mycp.c

clean:
	rm -f mycp *.o
