CFLAGS = -O2 -Wall -Wextra -Wno-unused-parameter
LDLIBS = -framework ApplicationServices -framework CoreFoundation

fixedock: fixedock.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)
	codesign --force --sign - --identifier local.fixedock $@

install: fixedock
	./fixedock install

uninstall: fixedock
	./fixedock uninstall

clean:
	rm -f fixedock

.PHONY: install uninstall clean
