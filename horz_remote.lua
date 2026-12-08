-- Optional S.Port MPU calibration; loaded only while a request is active.
local sensorId, ackSensorId, dataId = 26, 27, 0x50FE
local token = (getTime() % 65535) + 1
local started, lastSend = getTime(), getTime() - 100

return function()
    if type(sportTelemetryPush) ~= "function" or type(sportTelemetryPop) ~= "function" then
        return "S.Port unavailable"
    end
    local id, frame, data, value = sportTelemetryPop()
    if id == ackSensorId and frame == 0x10 and data == dataId and
        value and math.floor(value / 256) == token then
        local status = value % 256
        if status == 1 then return "MCU saved" end
        if status == 2 then return "MCU not ready" end
        if status == 3 then return "Model moved" end
        if status == 5 then return "Gyro moving" end
        if status == 6 then return "Acc unstable" end
        if status == 7 then return "Acc not 1g" end
        if status >= 10 and status <= 183 then
            return string.format("Acc %.2fg", (status - 10) / 50)
        end
        return "MCU error"
    end
    if getTime() - started > 1200 then return "No confirmation" end
    if getTime() - lastSend >= 100 then
        local queued = sportTelemetryPush(sensorId, 0x31, dataId, token)
        if queued == nil then return "Wrong protocol" end
        lastSend = getTime()
    end
end
