CFLAGS = -O2 -Wall -Wextra $(shell pkg-config --cflags gtk+-3.0 poppler-glib)
LDLIBS = $(shell pkg-config --libs gtk+-3.0 poppler-glib) -lm

# the icon may be next to the source folder or inside it, with or without a capital
ICON = $(firstword $(wildcard ../assets/Liber.ico assets/Liber.ico \
          ../assets/liber.ico assets/liber.ico))
BIN = $(HOME)/.local/bin
DATA = $(HOME)/.local/share

Liber: Liber.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

icon:
	@test -n "$(ICON)" || { echo "Icon not found: put Liber.ico in ../assets/ or assets/ (current folder: $(CURDIR))"; exit 1; }
	@echo "Using icon: $(ICON)"

# adds Liber to the application menu, with its icon
install: Liber icon
	install -Dm755 Liber $(BIN)/Liber
	mkdir -p $(DATA)/icons
	./Liber --convert-icon $(ICON) $(DATA)/icons/Liber.png
	mkdir -p $(DATA)/applications
	printf '[Desktop Entry]\nType=Application\nName=Liber\nExec="%s" %%f\nIcon=%s\nMimeType=application/pdf;\nCategories=Office;Viewer;\nStartupWMClass=Liber\n' \
		"$(BIN)/Liber" "$(DATA)/icons/Liber.png" > $(DATA)/applications/Liber.desktop

uninstall:
	rm -f $(BIN)/Liber $(DATA)/icons/Liber.png $(DATA)/applications/Liber.desktop

clean:
	rm -f Liber

.PHONY: install uninstall clean

VERSION = 1.0
PACKAGE = Liber-$(VERSION)-linux-$(shell uname -m)

# portable archive: program, README and icon folder
release: Liber icon
	rm -rf $(PACKAGE)
	mkdir -p $(PACKAGE)/assets
	cp Liber README.md $(PACKAGE)/
	cp $(ICON) $(PACKAGE)/assets/Liber.ico
	strip $(PACKAGE)/Liber
	tar czf $(PACKAGE).tar.gz $(PACKAGE)
	rm -rf $(PACKAGE)

.PHONY: release icon
