package main

// Renderer that draws nothing. Used by the character checker so that no window,
// OpenGL/Vulkan context or sound device is needed. Only the calls the loaders
// make (texture and shader creation) are implemented; any other call panics on
// the embedded nil interface, which the checker reports as a failure.

type Texture_Null struct {
	w, h int32
	uv   [4]float32
}

func (t *Texture_Null) SetData(data []byte)                                         {}
func (t *Texture_Null) SetSubData(data []byte)                                      {}
func (t *Texture_Null) SetSubData2(data []byte, x, y, width, height, stride int32)  {}
func (t *Texture_Null) SetDataG(data []byte, mag, min, ws, wt TextureSamplingParam) {}
func (t *Texture_Null) SetPixelData(data []float32)                                 {}
func (t *Texture_Null) IsValid() bool                                               { return true }
func (t *Texture_Null) GetWidth() int32                                             { return t.w }
func (t *Texture_Null) GetHeight() int32                                            { return t.h }
func (t *Texture_Null) GetUV() [4]float32                                           { return t.uv }
func (t *Texture_Null) CopyData(src *Texture)                                       {}
func (t *Texture_Null) MarkNonSwappable()                                           {}

type Renderer_Null struct {
	Renderer
}

func (r *Renderer_Null) GetName() string       { return "Headless" }
func (r *Renderer_Null) DebugInfo() string     { return "Headless (no rendering)" }
func (r *Renderer_Null) Init()                 {}
func (r *Renderer_Null) Close()                {}
func (r *Renderer_Null) BeginFrame(bool)       {}
func (r *Renderer_Null) EndFrame()             {}
func (r *Renderer_Null) Await()                {}
func (r *Renderer_Null) IsModelEnabled() bool  { return false }
func (r *Renderer_Null) IsShadowEnabled() bool { return false }
func (r *Renderer_Null) NewWorkerThread() bool { return false }
func (r *Renderer_Null) SetVSync(int)          {}

func (r *Renderer_Null) LoadCustomSpriteShader(shaderName string, shaderData []byte) uint32 {
	return 0
}
func (r *Renderer_Null) UnloadCustomSpriteShader(shaderName string) {}

func (r *Renderer_Null) newTexture(width, height, depth int32, filter bool) (Texture, error) {
	return &Texture_Null{w: width, h: height, uv: [4]float32{0, 0, 1, 1}}, nil
}
func (r *Renderer_Null) newPaletteTexture(slot [2]uint32, offset [2]int32, uvst [4]float32) Texture {
	return &Texture_Null{w: 256, h: 1, uv: uvst}
}
func (r *Renderer_Null) newSubTexture(tex Texture, width, height int32, uvst [4]float32) Texture {
	return &Texture_Null{w: width, h: height, uv: uvst}
}
func (r *Renderer_Null) newModelTexture(width, height, depth int32, filter bool) (Texture, error) {
	return &Texture_Null{w: width, h: height, uv: [4]float32{0, 0, 1, 1}}, nil
}
func (r *Renderer_Null) newDataTexture(width, height int32) (Texture, error) {
	return &Texture_Null{w: width, h: height, uv: [4]float32{0, 0, 1, 1}}, nil
}
func (r *Renderer_Null) newHDRTexture(width, height int32) (Texture, error) {
	return &Texture_Null{w: width, h: height, uv: [4]float32{0, 0, 1, 1}}, nil
}
func (r *Renderer_Null) newCubeMapTexture(widthHeight int32, mipmap bool, lowestMipLevel int32) (Texture, error) {
	return &Texture_Null{w: widthHeight, h: widthHeight, uv: [4]float32{0, 0, 1, 1}}, nil
}

// Sets up just what character loading and compiling need, in place of System.init
// (which would create a window, a GPU context, audio and the Lua state).
func ccInitHeadless() {
	sys.setGameSize(int32(sys.gameWidth), int32(sys.gameHeight))
	for i := range sys.cgi {
		sys.cgi[i].palInfo = make(map[int]PalInfo)
	}
	gfx = &Renderer_Null{}
	gfxFont = nil
	for i := range sys.stringPool {
		sys.stringPool[i] = *NewStringPool()
	}
	sys.loadedCustomShaders = make(map[string]bool)
	CreatePalTexture(2048)
	sys.whitePalTex = NewPaletteTexture()
	sys.SpriteTextureAtlas.textureSize = 2048
	sys.fightScreen.localcoord = [2]int32{320, 240}
	// The real loader loads the common FX (data/gofx etc.) before every match. Without them the
	// compiler does not know the GO prefix and the default characters fail to compile.
	chk(loadCommonFightFx("", true))
}
