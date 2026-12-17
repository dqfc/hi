package server

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"syscall"
	"time"
)

// Converting videos with ffmpeg, which has to be installed on the server or lie
// next to hi-server. Every video becomes an MP4, which phones and Windows play, and
// a WebM, which Pale Moon plays by itself on Linux.

const (
	maxVideoTime = 30 * time.Minute // length of a video
	maxVideoSize = 8000000          // bytes of each converted file
	maxConvert   = time.Hour        // time spent on one
)

// Uploads are untrusted. Playlists and the like could make ffmpeg open other files,
// so it may read only plain video containers, from disk, in common codecs.
var ffmpegInput = []string{"-protocol_whitelist", "file", "-max_pixels", "36000000",
	"-format_whitelist", "mov,mp4,m4a,3gp,3g2,mj2,matroska,webm,avi,asf,flv,mpeg,mpegts,ogg",
	"-codec_whitelist", "h264,hevc,vp8,vp9,libvpx,libvpx-vp9,av1,libdav1d,libaom-av1,mpeg4,msmpeg4v1,msmpeg4v2,msmpeg4,h263,flv,mjpeg,mpeg1video,mpeg2video,mpegvideo,wmv1,wmv2,wmv3,vc1,theora," +
		"aac,aac_latm,mp3,mp3float,mp2,mp2float,ac3,eac3,opus,libopus,vorbis,flac,alac,amrnb,amrwb,wmav1,wmav2,wmapro,pcm_s16le,pcm_s16be,pcm_s24le,pcm_u8,pcm_f32le,pcm_mulaw,pcm_alaw"}

type converter struct{ ffmpeg, ffprobe string }

// findConverter returns nil if ffmpeg is missing.
func findConverter(home string) *converter {
	find := func(name string) string {
		if p := filepath.Join(home, name); exec.Command(p, "-version").Run() == nil {
			return p
		}
		p, _ := exec.LookPath(name)
		return p
	}
	c := &converter{find("ffmpeg"), find("ffprobe")}
	if c.ffmpeg == "" || c.ffprobe == "" {
		return nil
	}
	return c
}

// run starts a program that gives way to everything else on the machine and ends
// together with the server.
func run(ctx context.Context, name string, args ...string) ([]byte, error) {
	runtime.LockOSThread() // Pdeathsig watches the thread
	defer runtime.UnlockOSThread()
	if nice, err := exec.LookPath("nice"); err == nil {
		name, args = nice, append([]string{"-n", "15", name}, args...)
	}
	c := exec.CommandContext(ctx, name, args...)
	c.SysProcAttr = &syscall.SysProcAttr{Pdeathsig: syscall.SIGKILL}
	c.Env = []string{"PATH=" + os.Getenv("PATH"), "LC_ALL=C"}
	var errs bytes.Buffer
	c.Stderr = &errs
	out, err := c.Output()
	if err != nil {
		t := strings.TrimSpace(errs.String())
		err = fmt.Errorf("%w: %s", err, t[max(0, len(t)-300):])
	}
	return out, err
}

type videoInfo struct {
	w, h    int
	seconds float64
}

func (c *converter) probe(ctx context.Context, path string) (*videoInfo, error) {
	args := append([]string{"-v", "error"}, ffmpegInput...)
	out, err := run(ctx, c.ffprobe, append(args, "-show_entries", "stream=width,height:stream_disposition=attached_pic:format=duration",
		"-select_streams", "v", "-of", "json", "file:"+path)...)
	if err != nil {
		return nil, err
	}
	var r struct {
		Streams []struct {
			Width, Height int
			Disposition   struct {
				Pic int `json:"attached_pic"`
			}
		}
		Format struct{ Duration string }
	}
	if err := json.Unmarshal(out, &r); err != nil {
		return nil, err
	}
	for _, s := range r.Streams {
		if s.Disposition.Pic == 0 && s.Width > 0 {
			d, _ := strconv.ParseFloat(r.Format.Duration, 64) // some recordings do not say
			return &videoInfo{s.Width, s.Height, d}, nil
		}
	}
	return nil, errors.New("no video")
}

// quality says how to squeeze a video. Bit rates are in kbit/s.
type quality struct {
	short, long, fps int // longest sides of the picture, upright or not
	video, audio     int
	rate             int // audio samples per second in the MP4
}

// fit picks the best quality for which a video stays below maxVideoSize: 360p and
// 32 kbit/s sound up to about eight minutes, then less and less.
func fit(seconds float64) quality {
	total := int(maxVideoSize * 8 * 0.95 / 1000 / max(seconds, 1))
	var q quality
	switch {
	case total >= 130:
		q = quality{360, 640, 20, 0, 32, 32000}
	case total >= 75:
		q = quality{240, 426, 15, 0, 32, 32000}
	case total >= 50:
		q = quality{240, 426, 12, 0, 16, 16000}
	default:
		q = quality{144, 256, 10, 0, 16, 16000}
	}
	q.video = min(180, total-q.audio-3) // 3 for the file's own tables
	return q
}

// filter keeps the shape of the picture, with square pixels and even sides.
func (q quality) filter() string {
	return fmt.Sprintf("fps=%d,scale=w='max(2,trunc(iw*sar))':h=ih,setsar=1,"+
		"scale=w='if(gte(iw,ih),min(%d,iw),min(%d,iw))':h='if(gte(iw,ih),min(%[3]d,ih),min(%[2]d,ih))':force_original_aspect_ratio=decrease:flags=bicubic,"+
		"scale=w='max(2,trunc(iw/2)*2)':h='max(2,trunc(ih/2)*2)',setsar=1,format=yuv420p", q.fps, q.long, q.short)
}

// convert writes base.mp4, base.webm and the still picture base.jpg.
func (c *converter) convert(ctx context.Context, in, base string) (*videoInfo, error) {
	ctx, cancel := context.WithTimeout(ctx, maxConvert)
	defer cancel()
	i, err := c.probe(ctx, in)
	if err != nil {
		return nil, errors.Join(errUser("This file is not a video that can be read."), err)
	}
	if i.seconds > maxVideoTime.Seconds()+1 {
		return nil, errUser(fmt.Sprintf("The video is longer than %d minutes.", int(maxVideoTime.Minutes())))
	}
	length := i.seconds
	if length <= 0 {
		length = maxVideoTime.Seconds()
	}
	q := fit(length)
	for try := 0; ; try++ {
		if err := c.encode(ctx, in, base, q); err != nil {
			return nil, errors.Join(errUser("This video could not be converted."), err)
		}
		var largest int64
		for _, ext := range []string{".mp4", ".webm"} {
			fi, err := os.Stat(base + ext)
			if err != nil {
				return nil, err
			}
			largest = max(largest, fi.Size())
		}
		if largest < maxVideoSize {
			break
		}
		if try == 3 {
			return nil, errUser(fmt.Sprintf("This video does not fit into %d MB. Try a shorter one.", maxVideoSize/1000000))
		}
		// The encoders overshot; ask for less by as much.
		over := float64(largest) * 8 / 1000 / length * (1 - 0.95*maxVideoSize/float64(largest))
		q.video = max(q.video-int(over)-2, 4)
	}
	if i, err = c.probe(ctx, base+".mp4"); err != nil {
		return nil, errors.Join(errUser("This video could not be converted."), err)
	}
	_, err = run(ctx, c.ffmpeg, "-hide_banner", "-nostdin", "-v", "error", "-y", "-ss", fmt.Sprintf("%.2f", min(i.seconds/3, 10)),
		"-i", "file:"+base+".mp4", "-frames:v", "1", "-q:v", "7", "-f", "mjpeg", "file:"+base+".jpg")
	return i, err
}

func (c *converter) encode(ctx context.Context, in, base string, q quality) error {
	k := func(n int) string { return strconv.Itoa(n) + "k" }
	args := append([]string{"-hide_banner", "-nostdin", "-v", "error", "-y", "-threads", "4"}, ffmpegInput...)
	args = append(args, "-i", "file:"+in)
	common := []string{"-map", "0:V:0", "-map", "0:a:0?", "-map_metadata", "-1", "-map_chapters", "-1", "-sn", "-dn",
		"-t", strconv.Itoa(int(maxVideoTime.Seconds())), "-vf", q.filter(), "-ac", "1", "-b:a", k(q.audio), "-g", strconv.Itoa(10 * q.fps), "-threads", "3"}
	args = append(append(args, common...), "-c:v", "libx264", "-preset", "medium", "-profile:v", "main", "-level", "3.0",
		"-crf", "32", "-maxrate", k(q.video), "-bufsize", k(3*q.video), "-c:a", "aac", "-ar", strconv.Itoa(q.rate), "-movflags", "+faststart", "-f", "mp4", "file:"+base+".mp4")
	args = append(append(args, common...), "-c:v", "libvpx-vp9", "-crf", "42", "-b:v", k(q.video*4/5), "-deadline", "realtime", "-cpu-used", "8", "-row-mt", "1",
		"-c:a", "libopus", "-ar", "48000", "-f", "webm", "file:"+base+".webm")
	_, err := run(ctx, c.ffmpeg, args...)
	return err
}
