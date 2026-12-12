AM_CPPFLAGS = -I$(top_srcdir)/art

bin_PROGRAMS = xchm

xchm_SOURCES = chmapp.cpp chmfile.cpp chmframe.cpp chmfshandler.cpp \
	chminputstream.cpp chmfontdialog.cpp chmhtmlnotebook.cpp \
	chmsearchpanel.cpp chmhtmlwindow.cpp chmfinddialog.cpp \
	chmindexpanel.cpp chmlistctrl.cpp hhcparser.cpp chmarchive.cpp

noinst_HEADERS = chmapp.h chmfile.h chmframe.h chmfshandler.h \
	chminputstream.h chmfontdialog.h chmhtmlnotebook.h \
	chmsearchpanel.h chmhtmlwindow.h wxstringutils.h \
	chmfinddialog.h chmindexpanel.h chmlistctrl.h hhcparser.h \
	chmarchive.h

xchm_LDADD = @LINKOPT@
#xchm_LDFLAGS=-pg

#all-local:
#	@REZ_COMMAND@

