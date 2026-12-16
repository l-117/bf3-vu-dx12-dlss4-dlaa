---@class ClientRenderEnhancer
---@overload fun():ClientRenderEnhancer
ClientRenderEnhancer = class('ClientRenderEnhancer')

function ClientRenderEnhancer:__init()
	self._Enabled = true
end

function ClientRenderEnhancer:OnExtensionLoaded()
	self:ApplyEngineRenderSettings()
	Console:Register('sharp', '查看或开关引擎原生去模糊与透明超采样 (on / off / status)', function(p_Args)
		local s_Mode = (p_Args and p_Args[1]) and string.lower(tostring(p_Args[1])) or 'status'
		if s_Mode == 'off' or s_Mode == '0' then
			self._Enabled = false
			self:ApplyEngineRenderSettings()
			print('[BF3-RenderEnhancer] Native engine de-blur & transparency SSAA: OFF')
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

---@param p_Partition DatabasePartition
function ClientRenderEnhancer:OnPartitionLoaded(p_Partition)
	if not self._Enabled or p_Partition == nil then
		return
	end
	for _, l_Instance in pairs(p_Partition.instances) do
		if l_Instance ~= nil and l_Instance:Is('MotionBlurComponentData') then
			local s_Mb = MotionBlurComponentData(l_Instance)
			s_Mb:MakeWritable()
			s_Mb.motionBlurEnable = false
		end
	end
end

function ClientRenderEnhancer:ApplyEngineRenderSettings()
	local s_RawWorld = ResourceManager:GetSettings('WorldRenderSettings')
	if s_RawWorld ~= nil then
		local s_World = WorldRenderSettings(s_RawWorld)
		s_World:MakeWritable()
		if self._Enabled then
			s_World.fxaaEnable = false
			s_World.motionBlurScale = 0.0
			s_World.motionBlurMax = 0.0
			if s_World.spotLightShadowmapResolution < 2048 then
				s_World.spotLightShadowmapResolution = 2048
			end
		else
			s_World.fxaaEnable = false
		end
	end

	local s_OkShader, s_RawShader = pcall(function()
		return ResourceManager:GetSettings('ShaderSystemSettings')
	end)
	if s_OkShader and s_RawShader ~= nil then
		pcall(function()
			local s_Shader = ShaderSystemSettings(s_RawShader)
			s_Shader:MakeWritable()
			s_Shader.dxTransparencySupersamplingEnable = self._Enabled
		end)
	end
end

function ClientRenderEnhancer:PrintStatus()
	local s_Fxaa = 'unknown'
	local s_Msaa = 'unknown'
	local s_Tssaa = 'unknown'
	local s_RawWorld = ResourceManager:GetSettings('WorldRenderSettings')
	if s_RawWorld ~= nil then
		local s_World = WorldRenderSettings(s_RawWorld)
		s_Fxaa = tostring(s_World.fxaaEnable)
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
		'[BF3-RenderEnhancer] Enabled=%s | FXAA=%s | MSAA=%sx | TransparencySSAA=%s | v3.1 Hotkeys: F7(NV-DLSS-Watermark) F8(Top-OSD) F10(DX12-DLAA/MV-TAA/SMAA/Bypass) F11(CAS)',
		tostring(self._Enabled), s_Fxaa, s_Msaa, s_Tssaa
	))
end

if g_ClientRenderEnhancer == nil then
	---@type ClientRenderEnhancer
	g_ClientRenderEnhancer = ClientRenderEnhancer()
end

return g_ClientRenderEnhancer
