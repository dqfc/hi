package server

import (
	"bytes"
	"encoding/binary"
	"image"
	"image/color"
	"image/draw"
	"image/gif"
	"image/jpeg"
	"image/png"
	"math"

	_ "golang.org/x/image/bmp"
	xdraw "golang.org/x/image/draw"
	_ "golang.org/x/image/webp"
)

const (
	maxImage     = 1000000     // bytes of a stored image
	maxPixels    = 50_000_000  // of an uploaded image
	maxGIFPixels = 200_000_000 // of all frames of an uploaded GIF together
	keepPixels   = 6_000_000   // larger images are scaled down to this
)

var errImage = errUser("That file is not a picture this site can read. Use JPEG, PNG, GIF, WebP or BMP.")
var errHuge = errUser("That picture has too many pixels. Make it smaller first.")

type picture struct {
	data []byte
	ext  string
	w, h int
}

// shrink turns an uploaded file into an image below maxImage bytes. Everything is
// decoded and encoded again, which also removes hidden data such as the location
// that phones store in photos.
func shrink(b []byte) (*picture, error) {
	c, kind, err := image.DecodeConfig(bytes.NewReader(b))
	if err != nil || c.Width < 1 || c.Height < 1 {
		return nil, errImage
	}
	if c.Width > 30000 || c.Height > 30000 || c.Width*c.Height > maxPixels {
		return nil, errHuge
	}
	if kind == "gif" {
		frames, pixels, ok := gifSize(b)
		if !ok {
			return nil, errImage
		}
		if pixels > maxGIFPixels || frames*c.Width*c.Height > 4*maxGIFPixels {
			return nil, errHuge
		}
		g, err := gif.DecodeAll(bytes.NewReader(b))
		if err != nil || len(g.Image) == 0 {
			return nil, errImage
		}
		if len(g.Image) > 1 {
			if p := shrinkGIF(g); p != nil {
				return p, nil
			}
		}
		im := image.NewRGBA(image.Rect(0, 0, c.Width, c.Height))
		draw.Draw(im, g.Image[0].Bounds(), g.Image[0], g.Image[0].Bounds().Min, draw.Over)
		return still(im, true)
	}
	im, _, err := image.Decode(bytes.NewReader(b))
	if err != nil {
		return nil, errImage
	}
	if kind == "jpeg" {
		im = turn(im, orientation(b))
	}
	return still(im, kind == "png" || kind == "bmp")
}

// still encodes a picture that does not move. Drawings stay PNG if that is small
// enough; transparent pictures always do, because JPEG has no transparency.
func still(im image.Image, drawing bool) (*picture, error) {
	if n := im.Bounds().Dx() * im.Bounds().Dy(); n > keepPixels {
		im = scale(im, math.Sqrt(keepPixels/float64(n)))
	}
	o, ok := im.(interface{ Opaque() bool })
	opaque := ok && o.Opaque()
	if drawing || !opaque {
		for {
			var out bytes.Buffer
			if err := png.Encode(&out, im); err != nil {
				return nil, err
			}
			if out.Len() < maxImage {
				return &picture{out.Bytes(), "png", im.Bounds().Dx(), im.Bounds().Dy()}, nil
			}
			if opaque {
				break
			}
			im = scale(im, min(0.9, 0.95*math.Sqrt(maxImage/float64(out.Len()))))
		}
	}
	for {
		for _, q := range []int{90, 82, 74, 66} {
			var out bytes.Buffer
			if err := jpeg.Encode(&out, im, &jpeg.Options{Quality: q}); err != nil {
				return nil, err
			}
			if out.Len() < maxImage {
				return &picture{out.Bytes(), "jpg", im.Bounds().Dx(), im.Bounds().Dy()}, nil
			}
		}
		im = scale(im, 0.8)
	}
}

func scale(im image.Image, f float64) image.Image {
	b := im.Bounds()
	to := image.Rect(0, 0, max(int(float64(b.Dx())*f), 1), max(int(float64(b.Dy())*f), 1))
	out := image.NewNRGBA(to)
	xdraw.CatmullRom.Scale(out, to, im, b, draw.Src, nil)
	return out
}

// orientation reads the Exif tag with which cameras say how to turn a photo.
func orientation(b []byte) int {
	for i := 2; i+4 <= len(b) && b[i] == 0xFF && b[i+1] != 0xDA; {
		n := int(binary.BigEndian.Uint16(b[i+2:]))
		if n < 2 || i+2+n > len(b) {
			break
		}
		seg := b[i+4 : i+2+n]
		if b[i+1] == 0xE1 && bytes.HasPrefix(seg, []byte("Exif\x00\x00")) && len(seg) >= 14 {
			t := seg[6:]
			var bo binary.ByteOrder = binary.LittleEndian
			if t[0] == 'M' {
				bo = binary.BigEndian
			}
			at := int64(bo.Uint32(t[4:]))
			if at+2 > int64(len(t)) {
				return 1
			}
			for k := range int64(bo.Uint16(t[at:])) {
				e := at + 2 + 12*k
				if e+12 > int64(len(t)) {
					return 1
				}
				if bo.Uint16(t[e:]) == 0x0112 {
					return int(bo.Uint16(t[e+8:]))
				}
			}
			return 1
		}
		i += 2 + n
	}
	return 1
}

// turn applies an Exif orientation from 2 to 8.
func turn(im image.Image, o int) image.Image {
	if o < 2 || o > 8 {
		return im
	}
	b := im.Bounds()
	w, h := b.Dx(), b.Dy()
	src := image.NewRGBA(image.Rect(0, 0, w, h))
	draw.Draw(src, src.Rect, im, b.Min, draw.Src)
	ow, oh := w, h
	if o >= 5 {
		ow, oh = h, w
	}
	out := image.NewRGBA(image.Rect(0, 0, ow, oh))
	for y := range oh {
		for x := range ow {
			var sx, sy int
			switch o {
			case 2:
				sx, sy = w-1-x, y
			case 3:
				sx, sy = w-1-x, h-1-y
			case 4:
				sx, sy = x, h-1-y
			case 5:
				sx, sy = y, x
			case 6:
				sx, sy = y, h-1-x
			case 7:
				sx, sy = w-1-y, h-1-x
			case 8:
				sx, sy = w-1-y, x
			}
			copy(out.Pix[out.PixOffset(x, y):][:4], src.Pix[src.PixOffset(sx, sy):][:4])
		}
	}
	return out
}

// gifSize adds up the frames of a GIF without decoding them, since a small file
// can unpack to a huge amount of memory.
func gifSize(b []byte) (frames, pixels int, ok bool) {
	if len(b) < 13 {
		return 0, 0, false
	}
	table := func(flags byte) int {
		if flags&0x80 == 0 {
			return 0
		}
		return 3 << (flags&7 + 1)
	}
	i := 13 + table(b[10])
	skip := func() { // data blocks
		for i < len(b) && b[i] != 0 {
			i += int(b[i]) + 1
		}
		i++
	}
	for i < len(b) {
		switch b[i] {
		case 0x21:
			i += 2
			skip()
		case 0x2C:
			if i+10 > len(b) {
				return frames, pixels, frames > 0
			}
			frames++
			pixels += int(binary.LittleEndian.Uint16(b[i+5:])) * int(binary.LittleEndian.Uint16(b[i+7:]))
			i += 11 + table(b[i+9])
			skip()
		default:
			return frames, pixels, frames > 0
		}
	}
	return frames, pixels, frames > 0
}

// shrinkGIF makes an animation smaller by scaling it down and, if that is not
// enough, leaving out frames. It returns nil if nothing worthwhile is left.
func shrinkGIF(g *gif.GIF) *picture {
	w, h := g.Config.Width, g.Config.Height
	if size := encodedGIF(&gif.GIF{Image: g.Image, Delay: g.Delay, LoopCount: g.LoopCount, Disposal: g.Disposal,
		Config: image.Config{ColorModel: g.Config.ColorModel, Width: w, Height: h}, BackgroundIndex: g.BackgroundIndex}); size != nil && len(size) < maxImage {
		return &picture{size, "gif", w, h}
	}
	f, step := 1.0, 1
	for range 10 {
		if s := math.Sqrt(keepPixels / 8 / float64(w*h)); f > s {
			f = s // 750,000 pixels a frame is plenty
		}
		tw, th := max(int(float64(w)*f), 1), max(int(float64(h)*f), 1)
		if max(tw, th) < 80 {
			return nil
		}
		out := encodedGIF(redraw(g, tw, th, step))
		if out == nil {
			return nil
		}
		if len(out) < maxImage {
			return &picture{out, "gif", tw, th}
		}
		r := maxImage / float64(len(out))
		if len(g.Image)/step > 24 && r < 0.6 && step < 4 {
			step++
			r *= float64(step) / float64(step-1)
		}
		f *= min(0.92, 0.95*math.Sqrt(r))
	}
	return nil
}

func encodedGIF(g *gif.GIF) []byte {
	var b bytes.Buffer
	if gif.EncodeAll(&b, g) != nil {
		return nil
	}
	return b.Bytes()
}

// redraw plays an animation and records every step-th frame at a new size. Frames
// hold only what changed, unless the animation has see-through parts: then every
// frame is complete and the screen is cleared in between.
func redraw(g *gif.GIF, w, h, step int) *gif.GIF {
	if out := replay(g, w, h, step, false); out != nil {
		return out
	}
	return replay(g, w, h, step, true)
}

// replay returns nil if clearing is off but needed.
func replay(g *gif.GIF, w, h, step int, clearing bool) *gif.GIF {
	full, size := image.Rect(0, 0, g.Config.Width, g.Config.Height), image.Rect(0, 0, w, h)
	canvas, small, shown := image.NewRGBA(full), image.NewRGBA(size), image.NewRGBA(size)
	saved := image.NewRGBA(full)
	out := &gif.GIF{LoopCount: g.LoopCount, Config: image.Config{Width: w, Height: h}}
	for i, fr := range g.Image {
		if g.Disposal[i] == gif.DisposalPrevious {
			copy(saved.Pix, canvas.Pix)
		}
		draw.Draw(canvas, fr.Bounds(), fr, fr.Bounds().Min, draw.Over)
		if i%step == 0 {
			xdraw.ApproxBiLinear.Scale(small, size, canvas, full, draw.Src, nil)
			if !clearing && !small.Opaque() {
				return nil
			}
			out.Image = append(out.Image, frame(small, shown, fr.Palette, clearing))
			out.Delay = append(out.Delay, 0)
			d := byte(gif.DisposalNone)
			if clearing {
				d = gif.DisposalBackground
			}
			out.Disposal = append(out.Disposal, d)
		}
		out.Delay[len(out.Delay)-1] += g.Delay[i]
		switch g.Disposal[i] {
		case gif.DisposalBackground:
			draw.Draw(canvas, fr.Bounds(), image.Transparent, image.Point{}, draw.Src)
		case gif.DisposalPrevious:
			copy(canvas.Pix, saved.Pix)
		}
	}
	return out
}

// frame reduces im to the colours of p. Without clearing, pixels that look the
// same in shown are left transparent, and shown is brought up to date.
func frame(im, shown *image.RGBA, p color.Palette, clearing bool) *image.Paletted {
	var pal color.Palette
	for _, c := range p {
		if _, _, _, a := c.RGBA(); a == 0xFFFF && len(pal) < 255 {
			pal = append(pal, c)
		}
	}
	if len(pal) == 0 {
		pal = color.Palette{color.Black}
	}
	none := uint8(len(pal))
	out := image.NewPaletted(im.Rect, append(pal[:none:none], color.Transparent))
	var nearest [1 << 15]uint16 // palette index + 1 by the top five bits of each colour
	differs := func(a, b uint8) bool { return max(a, b)-min(a, b) > 5 }
	for i := range out.Pix {
		c, old := im.Pix[4*i:4*i+4:4*i+4], shown.Pix[4*i:4*i+4:4*i+4]
		if c[3] < 128 || !clearing && old[3] == 255 && !differs(c[0], old[0]) && !differs(c[1], old[1]) && !differs(c[2], old[2]) {
			out.Pix[i] = none
			continue
		}
		copy(old, c)
		k := int(c[0]>>3)<<10 | int(c[1]>>3)<<5 | int(c[2]>>3)
		if nearest[k] == 0 {
			nearest[k] = uint16(pal.Index(color.RGBA{c[0], c[1], c[2], 255})) + 1
		}
		out.Pix[i] = uint8(nearest[k] - 1)
	}
	return out
}
