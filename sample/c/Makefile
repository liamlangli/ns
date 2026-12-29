# Included by the root Makefile.
SAMPLE_EVAL = $(NS_BINDIR)/sample/eval$(NS_SUFFIX)

.PHONY: sample
sample: $(SAMPLE_EVAL)

$(SAMPLE_EVAL): sample/c/eval.c $(NS_HEADERS) $(NS_LIB)
	$(Q)$(NS_MKDIR) $(@D)
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -o $@ $< $(NS_INC) $(NS_CFLAGS) $(NS_LIB) $(NS_LDFLAGS)
