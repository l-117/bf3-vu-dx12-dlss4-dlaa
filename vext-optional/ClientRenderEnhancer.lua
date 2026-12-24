---@class ClientRenderEnhancer
---@overload fun():ClientRenderEnhancer
ClientRenderEnhancer = class('ClientRenderEnhancer')

function ClientRenderEnhancer:__init()
	self._Enabled = true
	self._SavedWorld = nil
	self._SavedTssaa = nil
	self._MotionBlurComponents = {}
end

function ClientRenderEnhancer:OnExtensionLoaded()
	self:ApplyEngineRenderSettings()
	Console:Register('sharp', '查看或开关引擎原生去模糊与透明超采样 (on / off / status)', function(p_Args)
		local s_Mode = (p_Args and p_Args[1]) and string.lower(tostring(p_Args[1])) or 'status'
		if s_Mode == 'off' or s_Mode == '0' then
			self._Enabled = false
			self:ApplyEngineRenderSettings()
			print('[BF3-RenderEnhancer] Native engine de-blur & transparency SSAA: OFF (restored original engine settings)')
		elseif s_Mode == 'on' or s_Mode == '1' then
			self._Enabled = true
			self:ApplyEngineRenderSettings()
			print('[BF3-RenderEnhancer] Native engine de-blur & transparency SSAA: ON')
		else
			self:PrintStatus()
		end
	end)
end

function ClientRenderEnhancer:OnLevelLoaded()
	self:ApplyEngineRenderSettings()
end

function ClientRenderEnhancer:OnLevelDestroy()
	self._MotionBlurComponents = {}
end

---@param p_Mb MotionBlurComponentData
function ClientRenderEnhancer:_TrackAndApplyMotionBlurComponent(p_Mb)
	local s_Key = tostring(p_Mb.instanceGuid)
	local s_Rec = self._MotionBlurComponents[s_Key]
	if s_Rec == nil then
		s_Rec = {
			instance = p_Mb,
			origEnable = p_Mb.motionBlurEnable
		}
		self._MotionBlurComponents[s_Key] = s_Rec
	else
		s_Rec.instance = p_Mb
	end

	p_Mb:MakeWritable()
	if self._Enabled then
		p_Mb.motionBlurEnable = false
	else
		p_Mb.motionBlurEnable = s_Rec.origEnable
	end
end

---@param p_Partition DatabasePartition
function ClientRenderEnhancer:OnPartitionLoaded(p_Partition)
	if p_Partition == nil then
		return
	end
	for _, l_Instance in pairs(p_Partition.instances) do
		if l_Instance ~= nil and l_Instance:Is('MotionBlurComponentData') then
			self:_TrackAndApplyMotionBlurComponent(MotionBlurComponentData(l_Instance))
		end
	end
end

function ClientRenderEnhancer:ApplyEngineRenderSettings()
	local s_RawWorld = ResourceManager:GetSettings('WorldRenderSettings')
	if s_RawWorld ~= nil then
		local s_World = WorldRenderSettings(s_RawWorld)
		if self._SavedWorld == nil then
			self._SavedWorld = {
				fxaaEnable = s_World.fxaaEnable,
				motionBlurEnable = s_World.motionBlurEnable,
				motionBlurScale = s_World.motionBlurScale,
				motionBlurMax = s_World.motionBlurMax,
				spotLightShadowmapResolution = s_World.spotLightShadowmapResolution
			}
		end
		s_World:MakeWritable()
		if self._Enabled then
			s_World.fxaaEnable = false
			s_World.motionBlurEnable = false
			s_World.motionBlurScale = 0.0
			s_World.motionBlurMax = 0.0
			if s_World.spotLightShadowmapResolution < 2048 then
				s_World.spotLightShadowmapResolution = 2048
			end
		elseif self._SavedWorld ~= nil then
			s_World.fxaaEnable = self._SavedWorld.fxaaEnable
			s_World.motionBlurEnable = self._SavedWorld.motionBlurEnable
			s_World.motionBlurScale = self._SavedWorld.motionBlurScale
			s_World.motionBlurMax = self._SavedWorld.motionBlurMax
			s_World.spotLightShadowmapResolution = self._SavedWorld.spotLightShadowmapResolution
		end
	end

	for s_Key, s_Rec in pairs(self._MotionBlurComponents) do
		local s_Ok, _ = pcall(function()
			if s_Rec.instance ~= nil then
				s_Rec.instance:MakeWritable()
				if self._Enabled then
					s_Rec.instance.motionBlurEnable = false
				else
					s_Rec.instance.motionBlurEnable = s_Rec.origEnable
				end
			end
		end)
		if not s_Ok then
			self._MotionBlurComponents[s_Key] = nil
		end
	end

	local s_OkShader, s_RawShader = pcall(function()
		return ResourceManager:GetSettings('ShaderSystemSettings')
	end)
	if s_OkShader and s_RawShader ~= nil then
		pcall(function()
			local s_Shader = ShaderSystemSettings(s_RawShader)
			if self._SavedTssaa == nil then
				self._SavedTssaa = s_Shader.dxTransparencySupersamplingEnable
			end
			s_Shader:MakeWritable()
			if self._Enabled then
				s_Shader.dxTransparencySupersamplingEnable = true
			else
				s_Shader.dxTransparencySupersamplingEnable = self._SavedTssaa
			end
		end)
	end
end

function ClientRenderEnhancer:PrintStatus()
	local s_Fxaa = 'unknown'
	local s_Mb = 'unknown'
	local s_Msaa = 'unknown'
	local s_Tssaa = 'unknown'
	local s_RawWorld = ResourceManager:GetSettings('WorldRenderSettings')
	if s_RawWorld ~= nil then
		local s_World = WorldRenderSettings(s_RawWorld)
		s_Fxaa = tostring(s_World.fxaaEnable)
		s_Mb = string.format('%s(scale=%.2f)', tostring(s_World.motionBlurEnable), s_World.motionBlurScale)
		s_Msaa = tostring(s_World.multisampleCount)
	end
	pcall(function()
		local s_RawShader = ResourceManager:GetSettings('ShaderSystemSettings')
		if s_RawShader ~= nil then
			local s_Shader = ShaderSystemSettings(s_RawShader)
			s_Tssaa = tostring(s_Shader.dxTransparencySupersamplingEnable)
		end
	end)
	print(string.format(
		'[BF3-RenderEnhancer] Enabled=%s | FXAA=%s | MotionBlur=%s | MSAA=%sx | TransparencySSAA=%s | v3.1.5 Hotkeys: F7(NV-DLSS-Watermark) F8(Top-OSD) F10(DX12-DLAA/MV-TAA/SMAA/Bypass) F11(CAS)',
		tostring(self._Enabled), s_Fxaa, s_Mb, s_Msaa, s_Tssaa
	))
end

if g_ClientRenderEnhancer == nil then
	---@type ClientRenderEnhancer
	g_ClientRenderEnhancer = ClientRenderEnhancer()
end

return g_ClientRenderEnhancer
