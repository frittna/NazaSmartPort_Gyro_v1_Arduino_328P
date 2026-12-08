-- MPU diagnostic and optional six-position calibration. Place in /SCRIPTS/TOOLS/.
local positions = { "Normal", "Upside down", "Nose down", "Nose up", "Left side down", "Right side down" }
local labels = { "N", "I", "D", "U", "L", "R" }
local rows, step, token = {}, 1, 0
local waiting, started, lastSend = false, 0, 0
local values, confirmed, message = {}, false, ""
local saveMode = 0

local function init()
    rows, step, token = {}, 1, (getTime() % 4095)
    waiting, values, confirmed, message = false, {}, false, ""
    saveMode = 0
end

local function run(event)
    if event == EVT_EXIT_BREAK then
        if saveMode == 1 then saveMode = 0 else return 1 end
    elseif event == EVT_ENTER_BREAK and step > 6 and not waiting then
        if saveMode == 0 then
            saveMode = 1
        elseif saveMode == 1 then
            token = (token % 4095) + 1
            started, lastSend = getTime(), getTime() - 100
            waiting, saveMode, message = true, 2, "Saving..."
        end
    elseif event == EVT_ENTER_BREAK and not waiting and step <= 6 then
        if type(sportTelemetryPush) ~= "function" or type(sportTelemetryPop) ~= "function" then
            message = "S.Port unavailable"
        else
            token = (token % 4095) + 1
            values, confirmed = {}, false
            started, lastSend = getTime(), getTime() - 100
            waiting, message = true, "Keep still"
        end
    end
    if waiting then
        for i = 1, 4 do
            local id, frame, dataId, value = sportTelemetryPop()
            if not id then break end
            if id == 27 and frame == 0x10 and value and math.floor(value / 4096) == token then
                local data = value % 4096
                if saveMode == 2 and dataId == 0x50F7 then
                    waiting = false
                    saveMode = (data == 1) and 3 or 4
                    message = (data == 1) and "SAVED: RELEVEL" or
                        ((data == 2) and "MPU not ready" or
                         ((data == 3) and "Invalid positions" or "Save error"))
                elseif saveMode == 0 and dataId >= 0x50F8 and dataId <= 0x50FA then
                    if data >= 2048 then data = data - 4096 end
                    values[dataId - 0x50F8 + 1] = data / 1024
                elseif saveMode == 0 and dataId == 0x50FB then
                    if data == 0 then confirmed = true
                    else
                        waiting = false
                        message = (data == 1) and "Moved! Retry" or
                            ((data == 2) and "MPU not ready" or "MPU error")
                    end
                end
            end
        end
        if waiting and saveMode == 0 and confirmed and values[1] and values[2] and values[3] then
            rows[step] = values
            step, waiting, message = step + 1, false, ""
        elseif waiting and getTime() - started > 1200 then
            waiting, message = false, (saveMode == 2) and "SAVE UNCONFIRMED" or "No response"
            if saveMode == 2 then saveMode = 4 end
        elseif waiting and getTime() - lastSend >= 100 then
            local dataId = (saveMode == 2) and 0x50FC or 0x50FD
            local payload = (saveMode == 2) and token or token + (step - 1) * 4096
            local queued = sportTelemetryPush(26, 0x31, dataId, payload)
            if queued == nil then
                waiting, message = false, "Wrong protocol"
                if saveMode == 2 then saveMode = 4 end
            end
            lastSend = getTime()
        end
    end
    lcd.clear()
    lcd.drawText(1, 0, "MPU RAW X Y Z", SMLSIZE + INVERS)
    for i = 1, 6 do
        local row = rows[i]
        local text = (i == step and ">" or " ") .. labels[i] .. " "
        if row then
            text = text .. string.format("%+.3f %+.3f %+.3f", row[1], row[2], row[3])
        else
            text = text .. "---"
        end
        lcd.drawText(1, 9 + (i - 1) * 7, text, SMLSIZE)
    end
    if step > 6 then
        local hint = (saveMode == 0) and "ENTER: CONFIRM EXIT: END" or
            ((saveMode == 1) and "SAVE? ENTER / EXIT" or message)
        lcd.drawText(1, 57, hint, SMLSIZE + INVERS)
    else
        local hint = (message ~= "") and message or positions[step] .. ": ENTER"
        lcd.drawText(1, 57, hint, SMLSIZE + INVERS)
    end
    return 0
end

return { init = init, run = run }

