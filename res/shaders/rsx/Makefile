RSX_CGC ?= $(shell which rsx-cgc 2>/dev/null || echo $(CURDIR)/../../../ps3dev/bin/rsx-cgc)

all:	v1.vp \
	yuv2rgb_v.vp \
	f_tex.fp \
	f_flat.fp \
	f_tex_blur.fp \
	yuv2rgb_1f_norm.fp \
	yuv2rgb_2f_norm.fp \
	f_flat_stencil.fp \
	f_tex_stencil.fp \
	f_tex_stencil_blur.fp

%.fp: ../cg/%.cg
	$(RSX_CGC) -profile rsx_fp -O3 -bin -o $@ $<

%.vp: ../cg/%.cg
	$(RSX_CGC) -profile rsx_vp -bin -o $@ $<

clean:
	@for f in *.fp *.vp; do \
		if [ -e "$$f" ]; then \
			gio trash "$$f" 2>/dev/null || true; \
		fi; \
	done

.PHONY: all clean
